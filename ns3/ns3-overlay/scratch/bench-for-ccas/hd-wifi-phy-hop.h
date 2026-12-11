#pragma once

#include "hd-parser.h"
#include "lines-link-gate.h"
#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/propagation-module.h"
#include "ns3/traffic-control-module.h"
#include "ns3/wifi-module.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace benchforccas
{

/**
 * Physical-level 802.11 half-duplex Wi-Fi Hop (`--wirelessEngine=phy` for WIFI4/5/6/7).
 * Uses:
 *  - `MatrixPropagationLossModel` (exact TxPower - rssi_dbm, no coordinate teleportation)
 *  - `ThompsonSamplingWifiManager` (realistic MCS adaptation & L2 retry dynamics)
 *  - Dynamic `RxNoiseFigure` from `rssi_dbm - sinr_db`
 *  - Real competing background `WifiNetDevice` STAs (`ELASTIC` TCP vs airtime-conserving `BURSTY/INELASTIC` UDP)
 *  - Safe queue resizing (`ap_queue_pkts`, `sta_queue_pkts`) & `ROAM_HOLD` / `HARD_HO_FLUSH`
 *  - `QDelayAccumTag` propagation for seamless multi-hop `e2e_qdelay` reporting
 */
class WifiPhyHop : public ns3::Object
{
  public:
    static constexpr double TX_POWER_DBM = 20.0;
    static constexpr uint32_t MTU_BYTES = 1500;

    static ns3::TypeId GetTypeId()
    {
        static ns3::TypeId tid = ns3::TypeId("ns3::WifiPhyHop").SetParent<ns3::Object>();
        return tid;
    }

    ns3::Ipv4Address Setup(ns3::Ptr<ns3::Node> staNode,
                           ns3::Ptr<ns3::Node> apNode,
                           ns3::Ipv4AddressHelper& ipv4,
                           const ParsedHdTrace& trace,
                           bool loopTrace,
                           double warmupS,
                           ns3::Time stopTime,
                           int64_t offsetMs)
    {
        m_trace = trace;
        m_loopTrace = loopTrace;
        m_warmupS = warmupS;
        m_stopTime = stopTime;
        m_offsetMs = std::max<int64_t>(0, offsetMs);

        const HdWirelessRow initRow = QueryHdStateAtMs(m_trace, m_offsetMs, m_loopTrace);
        uint32_t maxBgUsers = 0;
        for (const auto& r : m_trace.rows)
        {
            maxBgUsers = std::max(maxBgUsers, r.bgUsers);
        }
        const uint32_t numBgStas = std::min(maxBgUsers, 6U);

        m_lossModel = ns3::CreateObject<ns3::MatrixPropagationLossModel>();
        ns3::Ptr<ns3::YansWifiChannel> channel = ns3::CreateObject<ns3::YansWifiChannel>();
        channel->SetPropagationDelayModel(
            ns3::CreateObject<ns3::ConstantSpeedPropagationDelayModel>());
        channel->SetPropagationLossModel(m_lossModel);

        ns3::YansWifiPhyHelper phy;
        phy.SetChannel(channel);
        phy.Set("TxPowerStart", ns3::DoubleValue(TX_POWER_DBM));
        phy.Set("TxPowerEnd", ns3::DoubleValue(TX_POWER_DBM));
        phy.Set("ChannelSettings", ns3::StringValue(BuildChannelSettings(initRow)));

        ns3::WifiHelper wifi;
        if (initRow.tech == "WIFI4") wifi.SetStandard(ns3::WIFI_STANDARD_80211n);
        else if (initRow.tech == "WIFI5") wifi.SetStandard(ns3::WIFI_STANDARD_80211ac);
        else wifi.SetStandard(ns3::WIFI_STANDARD_80211ax);
        wifi.SetRemoteStationManager("ns3::ThompsonSamplingWifiManager");

        // Keep inner WifiMacQueue compact so buffering & safe resizing stay in TrafficControlLayer
        ns3::Config::SetDefault("ns3::WifiMacQueue::MaxSize", ns3::StringValue("24p"));
        ns3::Config::SetDefault("ns3::ArpCache::WaitReplyTimeout",
                                ns3::TimeValue(ns3::MilliSeconds(150)));

        ns3::NodeContainer bgStaNodes;
        if (numBgStas > 0)
        {
            bgStaNodes.Create(numBgStas);
            ns3::InternetStackHelper internet;
            internet.Install(bgStaNodes);
        }

        ns3::WifiMacHelper mac;
        ns3::Ssid ssid = ns3::Ssid("copa-hd-wifi");
        mac.SetType("ns3::StaWifiMac",
                    "Ssid",
                    ns3::SsidValue(ssid),
                    "ActiveProbing",
                    ns3::BooleanValue(true),
                    "WaitBeaconTimeout",
                    ns3::TimeValue(ns3::MilliSeconds(40)));
        ns3::NetDeviceContainer staDev = wifi.Install(phy, mac, staNode);
        ns3::NetDeviceContainer bgStaDevs;
        if (numBgStas > 0)
        {
            mac.SetType("ns3::StaWifiMac",
                        "Ssid",
                        ns3::SsidValue(ssid),
                        "ActiveProbing",
                        ns3::BooleanValue(false),
                        "WaitBeaconTimeout",
                        ns3::TimeValue(ns3::MilliSeconds(40)));
            bgStaDevs = wifi.Install(phy, mac, bgStaNodes);
        }
        mac.SetType("ns3::ApWifiMac",
                    "Ssid",
                    ns3::SsidValue(ssid),
                    "BeaconInterval",
                    ns3::TimeValue(ns3::MicroSeconds(30720)));
        ns3::NetDeviceContainer apDev = wifi.Install(phy, mac, apNode);

        // Mobility (positions only used for distinct MobilityModel handles in MatrixPropagationLossModel)
        ns3::MobilityHelper mob;
        mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mob.Install(apNode);
        mob.Install(staNode);
        if (numBgStas > 0)
        {
            mob.Install(bgStaNodes);
        }
        m_apMob = apNode->GetObject<ns3::MobilityModel>();
        m_staMob = staNode->GetObject<ns3::MobilityModel>();
        m_apMob->SetPosition(ns3::Vector(0.0, 0.0, 2.0));
        m_staMob->SetPosition(ns3::Vector(3.0, 0.0, 1.0));
        for (uint32_t i = 0; i < numBgStas; ++i)
        {
            ns3::Ptr<ns3::MobilityModel> bm = bgStaNodes.Get(i)->GetObject<ns3::MobilityModel>();
            bm->SetPosition(ns3::Vector(2.0 + 0.5 * i, 1.0, 1.0));
            m_bgMobs.push_back(bm);
        }

        m_staWifi = ns3::DynamicCast<ns3::WifiNetDevice>(staDev.Get(0));
        m_apWifi = ns3::DynamicCast<ns3::WifiNetDevice>(apDev.Get(0));
        if (m_staWifi && m_staWifi->GetPhy())
        {
            m_staWifi->GetPhy()->SetFixedPhyBand(false);
        }
        if (m_apWifi && m_apWifi->GetPhy())
        {
            m_apWifi->GetPhy()->SetFixedPhyBand(false);
        }

        // Install FifoQueueDisc on AP (downlink) and primary STA (uplink)
        const uint32_t initApQ =
            static_cast<uint32_t>(std::clamp<uint64_t>(initRow.apQueuePkts, 16ULL, 10000ULL));
        const uint32_t initStaQ =
            static_cast<uint32_t>(std::clamp<uint64_t>(initRow.staQueuePkts, 16ULL, 10000ULL));

        ns3::TrafficControlHelper tchSta;
        tchSta.SetRootQueueDisc("ns3::FifoQueueDisc",
                                "MaxSize",
                                ns3::QueueSizeValue(
                                    ns3::QueueSize(ns3::QueueSizeUnit::PACKETS, initStaQ)));
        ns3::QueueDiscContainer staQds = tchSta.Install(staDev);
        m_staQdisc = staQds.Get(0);

        ns3::TrafficControlHelper tchAp;
        if (initRow.apQdisc == "FQ")
        {
            // Flow-isolated Deficit Round Robin (DRR) queue disc matching plan.md `ap_qdisc=FQ`
            tchAp.SetRootQueueDisc("ns3::FqCoDelQueueDisc",
                                   "MaxSize",
                                   ns3::QueueSizeValue(
                                       ns3::QueueSize(ns3::QueueSizeUnit::PACKETS, initApQ)),
                                   "UseEcn",
                                   ns3::BooleanValue(false),
                                   "Target",
                                   ns3::StringValue("10ms"),
                                   "Interval",
                                   ns3::StringValue("100ms"));
        }
        else
        {
            tchAp.SetRootQueueDisc("ns3::FifoQueueDisc",
                                   "MaxSize",
                                   ns3::QueueSizeValue(
                                       ns3::QueueSize(ns3::QueueSizeUnit::PACKETS, initApQ)));
        }
        ns3::QueueDiscContainer apQds = tchAp.Install(apDev);
        m_apQdisc = apQds.Get(0);

        // Hook queue enqueue/dequeue traces to accumulate Hop-1 Wi-Fi queuing delay
        if (m_staQdisc)
        {
            m_staQdisc->TraceConnectWithoutContext(
                "Enqueue",
                ns3::MakeCallback(&WifiPhyHop::OnUlEnqueue, this));
            m_staQdisc->TraceConnectWithoutContext(
                "Dequeue",
                ns3::MakeCallback(&WifiPhyHop::OnUlDequeue, this));
            m_staQdisc->TraceConnectWithoutContext(
                "DropBeforeEnqueue",
                ns3::MakeCallback(&WifiPhyHop::OnUlDrop, this));
        }
        if (m_apQdisc)
        {
            m_apQdisc->TraceConnectWithoutContext(
                "Enqueue",
                ns3::MakeCallback(&WifiPhyHop::OnDlEnqueue, this));
            m_apQdisc->TraceConnectWithoutContext(
                "Dequeue",
                ns3::MakeCallback(&WifiPhyHop::OnDlDequeue, this));
            m_apQdisc->TraceConnectWithoutContext(
                "DropBeforeEnqueue",
                ns3::MakeCallback(&WifiPhyHop::OnDlDrop, this));
        }

        ns3::Ipv4InterfaceContainer staIf = ipv4.Assign(staDev);
        ns3::Ipv4InterfaceContainer bgIfs;
        if (numBgStas > 0)
        {
            bgIfs = ipv4.Assign(bgStaDevs);
        }
        ipv4.Assign(apDev);
        ipv4.NewNetwork();

        // Install dual-mode background competing traffic from AP -> background STAs
        for (uint32_t i = 0; i < numBgStas; ++i)
        {
            const uint16_t udpPort = 7100 + i;
            ns3::PacketSinkHelper udpSink("ns3::UdpSocketFactory",
                                          ns3::InetSocketAddress(ns3::Ipv4Address::GetAny(), udpPort));
            ns3::ApplicationContainer sa = udpSink.Install(bgStaNodes.Get(i));
            sa.Start(ns3::Seconds(0.0));
            sa.Stop(stopTime);

            ns3::OnOffHelper udpOn("ns3::UdpSocketFactory",
                                   ns3::InetSocketAddress(bgIfs.GetAddress(i), udpPort));
            udpOn.SetAttribute("OnTime",
                               ns3::StringValue("ns3::ConstantRandomVariable[Constant=1]"));
            udpOn.SetAttribute("OffTime",
                               ns3::StringValue("ns3::ConstantRandomVariable[Constant=0]"));
            udpOn.SetAttribute("PacketSize", ns3::UintegerValue(1400));
            udpOn.SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate("100kbps")));
            ns3::ApplicationContainer ua = udpOn.Install(apNode);
            ua.Start(ns3::Seconds(0.15 + 0.01 * i));
            ua.Stop(stopTime);
            m_bgUdpApps.push_back(ua.Get(0));

            const uint16_t tcpPort = 7200 + i;
            ns3::PacketSinkHelper tcpSink("ns3::TcpSocketFactory",
                                          ns3::InetSocketAddress(ns3::Ipv4Address::GetAny(), tcpPort));
            ns3::ApplicationContainer tsa = tcpSink.Install(bgStaNodes.Get(i));
            tsa.Start(ns3::Seconds(0.0));
            tsa.Stop(stopTime);

            ns3::OnOffHelper tcpOn("ns3::TcpSocketFactory",
                                   ns3::InetSocketAddress(bgIfs.GetAddress(i), tcpPort));
            tcpOn.SetAttribute("OnTime",
                               ns3::StringValue("ns3::ConstantRandomVariable[Constant=1]"));
            tcpOn.SetAttribute("OffTime",
                               ns3::StringValue("ns3::ConstantRandomVariable[Constant=0]"));
            tcpOn.SetAttribute("PacketSize", ns3::UintegerValue(1448));
            tcpOn.SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate("10kbps")));
            ns3::ApplicationContainer ta = tcpOn.Install(apNode);
            ta.Start(ns3::Seconds(0.20 + 0.01 * i));
            ta.Stop(stopTime);
            m_bgTcpApps.push_back(ta.Get(0));
        }

        ApplyRowState(initRow, 0, true);
        ScheduleTraceEvents(stopTime);
        return staIf.GetAddress(0);
    }

    uint64_t GetQueueOccupancyBytes() const
    {
        return m_staQdisc ? (m_staQdisc->GetNPackets() * MTU_BYTES) : 0ULL;
    }
    uint64_t GetTailDrops() const { return m_tailDrops; }
    uint64_t GetPolicerDrops() const { return 0ULL; }
    uint64_t GetPhysDrops() const { return m_physDrops; }
    uint64_t GetFlushDrops() const { return m_flushDrops; }
    const std::vector<double>& GetQDelaysMs() const { return m_ulQDelaysMs; }
    const std::vector<double>& GetE2eQDelaysMs() const { return m_ulE2eQDelaysMs; }

  private:
    static std::string BuildChannelSettings(const HdWirelessRow& r)
    {
        const std::string band = (r.freqMhz < 3000) ? "BAND_2_4GHZ" : "BAND_5GHZ";
        uint32_t bw = r.bwMhz;
        if (band == "BAND_2_4GHZ" && bw > 40)
        {
            bw = 40;
        }
        else if (bw != 20 && bw != 40 && bw != 80 && bw != 160)
        {
            bw = (band == "BAND_2_4GHZ") ? 20 : 80;
        }
        return "{0, " + std::to_string(bw) + ", " + band + ", 0}";
    }

    bool PastWarmup() const { return ns3::Simulator::Now().GetSeconds() >= m_warmupS; }

    void OnUlEnqueue(ns3::Ptr<const ns3::QueueDiscItem> item)
    {
        if (!item || !item->GetPacket()) return;
        m_ulEnq[item->GetPacket()->GetUid()] = ns3::Simulator::Now();
    }

    void OnUlDequeue(ns3::Ptr<const ns3::QueueDiscItem> item)
    {
        if (!item || !item->GetPacket()) return;
        ns3::Ptr<ns3::Packet> p = item->GetPacket();
        auto it = m_ulEnq.find(p->GetUid());
        if (it == m_ulEnq.end()) return;
        const ns3::Time enq = it->second;
        m_ulEnq.erase(it);
        const uint64_t hopQNs = static_cast<uint64_t>(
            std::max<int64_t>(0, (ns3::Simulator::Now() - enq).GetNanoSeconds()));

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
            m_ulQDelaysMs.push_back(static_cast<double>(hopQNs) / 1e6);
            m_ulE2eQDelaysMs.push_back(static_cast<double>(e2eQNs) / 1e6);
        }
    }

    void OnUlDrop(ns3::Ptr<const ns3::QueueDiscItem>, const char*)
    {
        if (PastWarmup()) m_tailDrops++;
    }

    void OnDlEnqueue(ns3::Ptr<const ns3::QueueDiscItem> item)
    {
        if (!item || !item->GetPacket()) return;
        m_dlEnq[item->GetPacket()->GetUid()] = ns3::Simulator::Now();
    }

    void OnDlDequeue(ns3::Ptr<const ns3::QueueDiscItem> item)
    {
        if (!item || !item->GetPacket()) return;
        m_dlEnq.erase(item->GetPacket()->GetUid());
    }

    void OnDlDrop(ns3::Ptr<const ns3::QueueDiscItem>, const char*)
    {
        if (PastWarmup()) m_dlTailDrops++;
    }

    void SafeResizeQueueDisc(ns3::Ptr<ns3::QueueDisc> qd, uint64_t targetPkts, bool isUplink)
    {
        if (!qd) return;
        const uint32_t safePkts = static_cast<uint32_t>(std::clamp<uint64_t>(targetPkts, 16ULL, 10000ULL));
        while (qd->GetNPackets() > safePkts)
        {
            ns3::Ptr<ns3::QueueDiscItem> item = qd->Dequeue();
            if (!item) break;
            if (isUplink && PastWarmup()) m_tailDrops++;
        }
        qd->SetMaxSize(ns3::QueueSize(ns3::QueueSizeUnit::PACKETS, safePkts));
    }

    void FlushQueueDisc(ns3::Ptr<ns3::QueueDisc> qd, bool countFlush)
    {
        if (!qd) return;
        while (qd->GetNPackets() > 0)
        {
            ns3::Ptr<ns3::QueueDiscItem> item = qd->Dequeue();
            if (!item) break;
            if (countFlush && PastWarmup()) m_flushDrops++;
        }
    }

    void ApplyRowState(const HdWirelessRow& r, int64_t nowMs, bool isInitial)
    {
        if (r.event == "END")
        {
            return;
        }

        if (!isInitial && IsFlushEvent(r.event))
        {
            FlushQueueDisc(m_staQdisc, true);
            FlushQueueDisc(m_apQdisc, false);
        }

        SafeResizeQueueDisc(m_staQdisc, r.staQueuePkts, true);
        SafeResizeQueueDisc(m_apQdisc, r.apQueuePkts, false);

        if (!isInitial && (r.freqMhz != m_curFreqMhz || r.bwMhz != m_curBwMhz))
        {
            const std::string chCfg = BuildChannelSettings(r);
            if (m_apWifi && m_apWifi->GetPhy())
            {
                m_apWifi->GetPhy()->SetAttribute("ChannelSettings", ns3::StringValue(chCfg));
            }
            if (m_staWifi && m_staWifi->GetPhy())
            {
                m_staWifi->GetPhy()->SetAttribute("ChannelSettings", ns3::StringValue(chCfg));
            }
        }
        m_curFreqMhz = r.freqMhz;
        m_curBwMhz = r.bwMhz;

        const double targetLossDb = std::clamp(TX_POWER_DBM - r.rssiDbm, 10.0, 130.0);
        const uint32_t holdMs = ParseHoldEventMs(r.event);
        if (!isInitial && holdMs > 0 && m_lossModel && m_staMob && m_apMob)
        {
            m_lossModel->SetLoss(m_staMob, m_apMob, 145.0, true);
            ns3::Simulator::Schedule(ns3::MilliSeconds(holdMs), [this, targetLossDb]() {
                if (m_lossModel && m_staMob && m_apMob)
                {
                    m_lossModel->SetLoss(m_staMob, m_apMob, targetLossDb, true);
                }
            });
        }
        else if (m_lossModel && m_staMob && m_apMob)
        {
            m_lossModel->SetLoss(m_staMob, m_apMob, targetLossDb, true);
        }

        // Update background STA path losses & airtime-conserving rates
        for (size_t i = 0; i < m_bgMobs.size(); ++i)
        {
            const double bgRssi = (r.hasSlowSta && i == 0) ? -78.0 : -55.0;
            m_lossModel->SetLoss(m_bgMobs[i], m_apMob, TX_POWER_DBM - bgRssi, true);
        }

        // Dynamic RxNoiseFigure from SINR using bandwidth-accurate k*T*B thermal noise
        const double bwHz = std::max(20e6, static_cast<double>(r.bwMhz) * 1e6);
        const double thermalDbm = -173.98 + 10.0 * std::log10(bwHz);
        const double noiseDbm = r.rssiDbm - r.sinrDb;
        const double targetNfDb = std::clamp(noiseDbm - thermalDbm, 3.0, 35.0);
        if (m_staWifi && m_staWifi->GetPhy())
        {
            m_staWifi->GetPhy()->SetRxNoiseFigure(targetNfDb);
        }
        if (m_apWifi && m_apWifi->GetPhy())
        {
            m_apWifi->GetPhy()->SetRxNoiseFigure(targetNfDb);
        }

        // Update background STA traffic (`ELASTIC` TCP vs airtime-conserving `BURSTY/INELASTIC` UDP)
        double dlMbps = 100.0;
        double ulMbps = 80.0;
        EstimateHdUncontendedMbps(r, dlMbps, ulMbps);
        const uint32_t kTotal = static_cast<uint32_t>(m_bgUdpApps.size());
        const uint32_t kActive = std::min(r.bgUsers, kTotal);
        const bool isElastic = (r.bgMode == "ELASTIC" && kActive > 0);
        const bool isBursty = (r.bgMode == "BURSTY");

        // Airtime conservation: lambda_bg = busy_load / (L_bg / R_bg_phy + T_oh)
        // Converted to offered Mbps across active background STAs.
        const double bgPhyMbps = std::max(12.0, dlMbps * (r.hasSlowSta ? 0.35 : 0.90));
        const double totalBgMbps =
            (r.busyLoad > 0.02 && !isElastic)
                ? std::clamp(r.busyLoad * bgPhyMbps * 0.85, 0.5, bgPhyMbps * 0.92)
                : 0.05;
        const uint32_t udpActiveCount = std::max(1U, kActive);
        const double perStaUdpMbps = totalBgMbps / static_cast<double>(udpActiveCount);

        for (uint32_t i = 0; i < kTotal; ++i)
        {
            const bool active = (i < std::max(kActive, (!isElastic && r.busyLoad > 0.05) ? 1U : 0U));
            if (isElastic && i < kActive)
            {
                m_bgTcpApps[i]->SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate("500Mbps")));
                m_bgUdpApps[i]->SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate("10kbps")));
            }
            else if (!isElastic && active)
            {
                m_bgTcpApps[i]->SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate("10kbps")));
                const double rateMbps = isBursty ? (perStaUdpMbps * 1.4) : perStaUdpMbps;
                const uint64_t bps = static_cast<uint64_t>(std::max(10e3, rateMbps * 1e6));
                m_bgUdpApps[i]->SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate(bps)));
                if (isBursty)
                {
                    m_bgUdpApps[i]->SetAttribute(
                        "OnTime",
                        ns3::StringValue("ns3::ConstantRandomVariable[Constant=0.04]"));
                    m_bgUdpApps[i]->SetAttribute(
                        "OffTime",
                        ns3::StringValue("ns3::ConstantRandomVariable[Constant=0.06]"));
                }
                else
                {
                    m_bgUdpApps[i]->SetAttribute(
                        "OnTime",
                        ns3::StringValue("ns3::ConstantRandomVariable[Constant=1.0]"));
                    m_bgUdpApps[i]->SetAttribute(
                        "OffTime",
                        ns3::StringValue("ns3::ConstantRandomVariable[Constant=0.0]"));
                }
            }
            else
            {
                m_bgTcpApps[i]->SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate("10kbps")));
                m_bgUdpApps[i]->SetAttribute("DataRate", ns3::DataRateValue(ns3::DataRate("10kbps")));
            }
        }
        (void)nowMs;
    }

    void ScheduleTraceEvents(ns3::Time stopTime)
    {
        if (m_trace.rows.empty() || m_trace.endMs <= 0) return;
        const int64_t stopMs = stopTime.GetMilliSeconds();
        const int64_t cycleMs = m_trace.endMs;
        const int64_t maxCycles = m_loopTrace ? (stopMs / cycleMs + 1) : 1;

        for (int64_t c = 0; c < maxCycles; ++c)
        {
            for (const auto& r : m_trace.rows)
            {
                if (r.event == "END") continue;
                int64_t simMs = c * cycleMs + r.timeMs - m_offsetMs;
                if (simMs < 0)
                {
                    if (m_loopTrace) simMs += cycleMs;
                    else continue;
                }
                if (simMs == 0 && c == 0) continue; // row 0 already applied
                if (simMs >= stopMs) continue;
                ns3::Simulator::Schedule(ns3::MilliSeconds(simMs), [this, r, simMs]() {
                    ApplyRowState(r, simMs, false);
                });
            }
        }
    }

    ParsedHdTrace m_trace;
    bool m_loopTrace{true};
    double m_warmupS{1.0};
    ns3::Time m_stopTime{ns3::Seconds(0)};
    int64_t m_offsetMs{0};

    ns3::Ptr<ns3::MatrixPropagationLossModel> m_lossModel;
    ns3::Ptr<ns3::MobilityModel> m_apMob;
    ns3::Ptr<ns3::MobilityModel> m_staMob;
    std::vector<ns3::Ptr<ns3::MobilityModel>> m_bgMobs;
    ns3::Ptr<ns3::WifiNetDevice> m_staWifi;
    ns3::Ptr<ns3::WifiNetDevice> m_apWifi;
    ns3::Ptr<ns3::QueueDisc> m_staQdisc;
    ns3::Ptr<ns3::QueueDisc> m_apQdisc;

    std::vector<ns3::Ptr<ns3::Application>> m_bgUdpApps;
    std::vector<ns3::Ptr<ns3::Application>> m_bgTcpApps;

    uint32_t m_curFreqMhz{5180};
    uint32_t m_curBwMhz{80};
    std::map<uint64_t, ns3::Time> m_ulEnq;
    std::map<uint64_t, ns3::Time> m_dlEnq;
    std::vector<double> m_ulQDelaysMs;
    std::vector<double> m_ulE2eQDelaysMs;
    uint64_t m_tailDrops{0};
    uint64_t m_dlTailDrops{0};
    uint64_t m_physDrops{0};
    uint64_t m_flushDrops{0};
};

} // namespace benchforccas
