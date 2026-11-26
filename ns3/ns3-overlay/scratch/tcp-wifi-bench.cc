/*
 * 802.11ax Wi-Fi + Full-Duplex Wired Two-Hop TCP CCA benchmark.
 *
 * Supports decoupled two-hop simulation:
 *   Hop 1 (Wireless Half-Duplex): `--wirelessTrace=datasets/wireless/.../*.csv`
 *       Drives ns-3 native 802.11ax MAC/PHY RSSI distance, competing STAs (`busy_load`),
 *       and per-AP/band/cell dynamic `FifoQueueDisc` resizing + roaming hold/flush.
 *   Hop 2 (Wired Full-Duplex):    `--wiredTrace=datasets/wired/.../*.csv`
 *       Drives full-duplex slot-level capacity, per-batch delay, `-1` drop slots, and dynamic queue
 *       on the AP <-> Server PointToPoint backhaul link!
 */
#include "mortise-workload.h"
#include "tcp-trace-bench/line-model.h"
#include "tcp-trace-bench/line-model.cc"
#include "tcp-trace-bench/link-gates.h"

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/flow-monitor-module.h"
#include "ns3/internet-module.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/traffic-control-module.h"
#include "ns3/wifi-module.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace ns3;

namespace
{

struct WirelessTraceRow
{
    double timeS{0.0};
    std::string tech{"WIFI"};
    std::string ssid{"WIFI_NET"};
    std::string apId{"AP_0"};
    uint32_t freqMhz{5180};
    double rssiDbm{-55.0};
    double rsrqDb{-3.0};
    double sinrDb{25.0};
    double txPhyMbps{300.0};
    double rxPhyMbps{300.0};
    double busyLoad{0.05};
    int64_t apQueuePkts{600};
    std::string event;
};

std::vector<WirelessTraceRow>
ParseWirelessTraceCsv(const std::string& path, double& outDurS)
{
    std::vector<WirelessTraceRow> rows;
    std::ifstream in(path);
    if (!in.good())
    {
        return rows;
    }
    std::string line;
    bool headerSkipped = false;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#') continue;
        if (!headerSkipped)
        {
            headerSkipped = true;
            continue;
        }
        std::vector<std::string> cols;
        std::string cur;
        bool inQuotes = false;
        for (char c : line)
        {
            if (c == '"') inQuotes = !inQuotes;
            else if (c == ',' && !inQuotes)
            {
                cols.push_back(cur);
                cur.clear();
            }
            else cur.push_back(c);
        }
        cols.push_back(cur);
        if (cols.size() < 12) continue;
        WirelessTraceRow r;
        try
        {
            double tMs = std::stod(cols[0]);
            r.timeS = tMs / 1000.0;
            outDurS = std::max(outDurS, r.timeS);
            r.tech = cols[1];
            r.ssid = cols[2];
            r.apId = cols[3];
            if (!cols[4].empty()) r.freqMhz = static_cast<uint32_t>(std::stoul(cols[4]));
            if (!cols[5].empty()) r.rssiDbm = std::stod(cols[5]);
            if (!cols[6].empty()) r.rsrqDb = std::stod(cols[6]);
            if (!cols[7].empty()) r.sinrDb = std::stod(cols[7]);
            if (!cols[8].empty()) r.txPhyMbps = std::stod(cols[8]);
            if (!cols[9].empty()) r.rxPhyMbps = std::stod(cols[9]);
            if (!cols[10].empty()) r.busyLoad = std::clamp(std::stod(cols[10]), 0.0, 0.90);
            if (!cols[11].empty()) r.apQueuePkts = std::stoll(cols[11]);
            if (cols.size() >= 13) r.event = cols[12];
        }
        catch (...)
        {
            continue;
        }
        rows.push_back(r);
    }
    return rows;
}

std::vector<double> g_rttMs;
uint64_t g_retx{0};
double g_warmupS{5.0};

std::string
BaseCc(const std::string& cc)
{
    return cc.substr(0, cc.find('+'));
}

bool
IsCopaKernelName(const std::string& name)
{
    const std::string cc = BaseCc(name);
    return cc == "copa" || cc == "copa-auto" || cc == "copa_auto" || cc == "copa_auto_nc" ||
           cc == "copa_auto_j0" || cc == "copa_auto_nc_j0" || cc == "copa_auto_nc_j3" || cc == "copa_orig" ||
           cc.rfind("copa-d", 0) == 0 || cc.rfind("copa_auto_theta", 0) == 0 ||
           cc.rfind("copa_auto_nc_theta", 0) == 0;
}

std::string
CcTypeName(const std::string& name)
{
    const std::string cc = BaseCc(name);
    if (cc == "cubic") return "ns3::TcpCubic";
    if (cc == "bbr") return "ns3::TcpBbr";
    if (cc == "bbr2" || cc == "bbrv2" || cc == "bbrv2l") return "ns3::TcpBbrV2";
    if (cc == "bbr3" || cc == "bbrv3" || cc == "bbrv3l") return "ns3::TcpBbrV3";
    if (cc == "vegas") return "ns3::TcpVegas";
    if (cc == "veno") return "ns3::TcpVeno";
    if (cc == "yeah") return "ns3::TcpYeah";
    if (cc == "illinois") return "ns3::TcpIllinois";
    if (cc == "westwood") return "ns3::TcpWestwoodPlus";
    if (cc == "hybla") return "ns3::TcpHybla";
    if (cc == "reno" || cc == "newreno") return "ns3::TcpLinuxReno";
    if (cc == "mortise_copa") return "ns3::TcpMortiseCopa";
    if (cc == "copa-auto-v2" || cc == "copa_auto_v2")
    {
        return "ns3::TcpCopaAutoV2";
    }
    if (IsCopaKernelName(name)) return "ns3::TcpCopaKernel";
    TypeId tid;
    NS_ABORT_MSG_UNLESS(TypeId::LookupByNameFailSafe(cc, &tid), "Unknown CC: " << cc);
    return cc;
}

void
ConfigureCc(uint32_t nodeId, std::string name, int32_t jitterUs, uint32_t copaClockUs)
{
    const std::string cc = BaseCc(name);
    if (cc == "mortise_copa")
    {
        Config::Set("/NodeList/" + std::to_string(nodeId) +
                        "/$ns3::TcpL4Protocol/SocketList/0/CongestionOps/$ns3::TcpMortiseCopa/CopaClockUs",
                    UintegerValue(std::max<uint32_t>(copaClockUs, 1U)));
        return;
    }
    if (cc == "copa-auto-v2" || cc == "copa_auto_v2")
    {
        const std::string path = "/NodeList/" + std::to_string(nodeId) +
            "/$ns3::TcpL4Protocol/SocketList/0/CongestionOps/$ns3::TcpCopaAutoV2/";
        Config::Set(path + "CopaClockUs", UintegerValue(std::max<uint32_t>(copaClockUs, 1U)));
        return;
    }
    if (!IsCopaKernelName(name))
    {
        return;
    }
    const std::string path = "/NodeList/" + std::to_string(nodeId) +
                             "/$ns3::TcpL4Protocol/SocketList/0/CongestionOps/$ns3::TcpCopaKernel/";
    const bool nosw = (name.find("+nosw") != std::string::npos);
    bool adaptive = false;
    bool modeSwitching = !nosw;
    int32_t effJitterUs = jitterUs;
    uint32_t thetaMilli = 500U;
    uint32_t initDeltaQ20 = 524288U; /* 0.50 * 2^20 */

    if (cc == "copa" || cc == "copa_orig")
    {
        initDeltaQ20 = 524288U;
    }
    else if (cc.rfind("copa-d", 0) == 0)
    {
        double d = std::stod(cc.substr(6));
        initDeltaQ20 = static_cast<uint32_t>(std::clamp(std::round(d * 1048576.0), 1049.0, 1048576.0));
    }
    else if (cc == "copa-auto" || cc == "copa_auto")
    {
        adaptive = true;
    }
    else if (cc == "copa_auto_nc")
    {
        adaptive = true;
        modeSwitching = false;
    }
    else if (cc == "copa_auto_j0")
    {
        adaptive = true;
        modeSwitching = !nosw;
        effJitterUs = 0;
    }
    else if (cc == "copa_auto_nc_j0")
    {
        adaptive = true;
        modeSwitching = false;
        effJitterUs = 0;
    }
    else if (cc == "copa_auto_nc_j3")
    {
        adaptive = true;
        modeSwitching = false;
        effJitterUs = 3000;
    }
    else if (cc.rfind("copa_auto_theta", 0) == 0)
    {
        double th = std::stod(cc.substr(15));
        adaptive = true;
        thetaMilli = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::round(th * 1000.0)), 10, 995));
    }
    else if (cc.rfind("copa_auto_nc_theta", 0) == 0)
    {
        double th = std::stod(cc.substr(18));
        adaptive = true;
        modeSwitching = false;
        thetaMilli = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::round(th * 1000.0)), 10, 995));
    }

    Config::Set(path + "Adaptive", BooleanValue(adaptive));
    Config::Set(path + "ModeSwitching", BooleanValue(modeSwitching));
    Config::Set(path + "JitterUs", IntegerValue(effJitterUs));
    Config::Set(path + "ThetaMilli", UintegerValue(thetaMilli));
    Config::Set(path + "InitDeltaQ20", UintegerValue(initDeltaQ20));
    Config::Set(path + "CopaClockUs", UintegerValue(std::max<uint32_t>(copaClockUs, 1U)));
}

void
RttTracer(Time /*oldVal*/, Time newVal)
{
    if (Simulator::Now().GetSeconds() >= g_warmupS && newVal.IsStrictlyPositive())
    {
        g_rttMs.push_back(newVal.GetSeconds() * 1000.0);
    }
}

void
RetxTracer(Ptr<const Packet>,
           const TcpHeader&,
           const Address&,
           const Address&,
           Ptr<const TcpSocketBase>)
{
    if (Simulator::Now().GetSeconds() >= g_warmupS)
    {
        g_retx++;
    }
}

void
ConnectSender(uint32_t nodeId)
{
    const std::string base = "/NodeList/" + std::to_string(nodeId) + "/$ns3::TcpL4Protocol/SocketList/0/";
    Config::ConnectWithoutContext(base + "RTT", MakeCallback(&RttTracer));
    Config::ConnectWithoutContext(base + "Retransmission", MakeCallback(&RetxTracer));
}

double
Percentile(std::vector<double> v, double p)
{
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t idx = std::min<size_t>(static_cast<size_t>(std::ceil(p / 100.0 * v.size())) - 1, v.size() - 1);
    return v[idx];
}

} // namespace

int
main(int argc, char* argv[])
{
    std::string cc = "copa_auto_nc";
    double distanceM = 5.0;
    double wallLossDb = 0.0;
    uint32_t channelWidthMhz = 80;
    uint32_t bgStas = 0;
    double bgMbpsEach = 0.0;
    uint32_t obssAps = 0;
    double obssMbpsEach = 25.0;
    double serverDelayMs = 10.0;
    double durS = 40.0;
    double warmupS = 5.0;
    double clockGranularityMs = 1.0;
    uint32_t copaClockUs = 1;
    int32_t jitterUs = -1;
    uint32_t seed = 1;
    uint32_t run = 1;
    bool capacityProbe = false;
    double capacityMbps = 0.0;
    double baseRttMs = 0.0;
    std::string workloadFile;
    std::string wirelessTrace;
    std::string wiredTrace;

    CommandLine cmd(__FILE__);
    cmd.AddValue("cc", "Congestion control algorithm", cc);
    cmd.AddValue("distanceM", "STA distance from AP in meters", distanceM);
    cmd.AddValue("wallLossDb", "Extra wall attenuation in dB", wallLossDb);
    cmd.AddValue("channelWidthMhz", "Wi-Fi channel width MHz (20/40/80)", channelWidthMhz);
    cmd.AddValue("bgStas", "Number of competing background STAs", bgStas);
    cmd.AddValue("bgMbpsEach", "UDP load per background STA in Mbps", bgMbpsEach);
    cmd.AddValue("obssAps", "Number of neighboring co-channel OBSS AP+STA pairs sharing the Wi-Fi channel", obssAps);
    cmd.AddValue("obssMbpsEach", "UDP interference load per OBSS neighbor AP in Mbps", obssMbpsEach);
    cmd.AddValue("serverDelayMs", "Wired backhaul one-way delay in ms (when --wiredTrace is omitted)", serverDelayMs);
    cmd.AddValue("durS", "Simulation duration in s", durS);
    cmd.AddValue("warmupS", "Warmup window in s", warmupS);
    cmd.AddValue("clockGranularityMs", "TCP ClockGranularity in ms", clockGranularityMs);
    cmd.AddValue("copaClockUs", "Copa clock quantization in us", copaClockUs);
    cmd.AddValue("jitterUs", "Override Copa-Auto jitter_us (-1=auto)", jitterUs);
    cmd.AddValue("seed", "RNG seed", seed);
    cmd.AddValue("run", "RNG run", run);
    cmd.AddValue("capacityProbe", "Run UDP capacity probe instead of TCP", capacityProbe);
    cmd.AddValue("capacityMbps", "Reference channel capacity Mbps from UDP probe", capacityMbps);
    cmd.AddValue("baseRttMs", "Reference unloaded base RTT ms", baseRttMs);
    cmd.AddValue("workloadFile", "Optional CSV workload file (time,size[,comment])", workloadFile);
    cmd.AddValue("wirelessTrace", "Hop-1 Wireless Mobility Trace CSV (datasets/wireless/...)", wirelessTrace);
    cmd.AddValue("wiredTrace", "Hop-2 Full-Duplex Wired Slot Trace CSV (datasets/wired/...)", wiredTrace);
    cmd.Parse(argc, argv);

    std::vector<WirelessTraceRow> wirelessRows;
    double traceDurS = 0.0;
    if (!wirelessTrace.empty())
    {
        wirelessRows = ParseWirelessTraceCsv(wirelessTrace, traceDurS);
        NS_ABORT_MSG_IF(wirelessRows.empty(), "No rows found in --wirelessTrace=" << wirelessTrace);
        warmupS = 0.0;
        if (bgStas == 0)
        {
            bgStas = 2;
        }
    }

    tracebench::LineV2ScenarioData wiredScenario;
    const bool hasWiredTrace = !wiredTrace.empty();
    if (hasWiredTrace)
    {
        wiredScenario = tracebench::ReadLineV2Csv(wiredTrace, serverDelayMs);
        traceDurS = (traceDurS > 0.5)
                        ? std::min(traceDurS, wiredScenario.endMs / 1000.0)
                        : (wiredScenario.endMs / 1000.0);
        serverDelayMs = 0.0; // Wired propagation delay is applied per-slot by MahimahiGate
        warmupS = 0.0;
    }
    if (traceDurS > 0.5)
    {
        durS = traceDurS;
    }

    RngSeedManager::SetSeed(seed);
    RngSeedManager::SetRun(run);
    const bool appMode = !workloadFile.empty() && !capacityProbe;
    g_warmupS = appMode ? 0.0 : warmupS;

    std::vector<double> wkArr;
    std::vector<uint32_t> wkSizes;
    if (appMode)
    {
        NS_ABORT_MSG_UNLESS(LoadMortiseWorkload(workloadFile, wkArr, wkSizes, 0.5),
                            "Failed to load workloadFile: " << workloadFile);
        durS = std::max(durS, wkArr.back() + 20.0);
    }

    Config::SetDefault("ns3::TcpSocket::SegmentSize", UintegerValue(1448));
    Config::SetDefault("ns3::TcpSocket::SndBufSize", UintegerValue(8 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocket::RcvBufSize", UintegerValue(8 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocketBase::Sack", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::ClockGranularity",
                       TimeValue(MilliSeconds(std::max(clockGranularityMs, 0.001))));
    Config::SetDefault("ns3::TcpSocketState::EnablePacing", BooleanValue(true));
    Config::SetDefault("ns3::TcpL4Protocol::RecoveryType", TypeIdValue(TcpPrrRecovery::GetTypeId()));
    if (!capacityProbe)
    {
        Config::SetDefault("ns3::TcpL4Protocol::SocketType",
                           TypeIdValue(TypeId::LookupByName(CcTypeName(cc))));
    }

    NodeContainer serverNode;
    serverNode.Create(1);
    NodeContainer apNode;
    apNode.Create(1);
    NodeContainer staNodes;
    staNodes.Create(1 + bgStas);

    PointToPointHelper backhaul;
    backhaul.SetDeviceAttribute("DataRate", StringValue("10Gbps"));
    backhaul.SetChannelAttribute("Delay", TimeValue(MilliSeconds(serverDelayMs)));
    NetDeviceContainer bhDevs = backhaul.Install(serverNode.Get(0), apNode.Get(0));

    // Attach Hop-2 Full-Duplex Wired Slot Trace (`--wiredTrace`) to AP <-> Server backhaul!
    Ptr<tracebench::MahimahiGate> wiredDownGate;
    Ptr<tracebench::MahimahiGate> wiredUpGate;
    if (hasWiredTrace)
    {
        Ptr<PointToPointNetDevice> srvDev = DynamicCast<PointToPointNetDevice>(bhDevs.Get(0));
        Ptr<PointToPointNetDevice> apBhDev = DynamicCast<PointToPointNetDevice>(bhDevs.Get(1));
        wiredDownGate = CreateObject<tracebench::MahimahiGate>();
        wiredDownGate->SetupLinesV2(apBhDev, wiredScenario.down, 600 * 1500ULL, true);
        apBhDev->SetReceiveErrorModel(wiredDownGate);

        wiredUpGate = CreateObject<tracebench::MahimahiGate>();
        wiredUpGate->SetupLinesV2(srvDev, wiredScenario.up, 600 * 1500ULL, false);
        srvDev->SetReceiveErrorModel(wiredUpGate);
    }

    YansWifiChannelHelper channel;
    channel.SetPropagationDelay("ns3::ConstantSpeedPropagationDelayModel");
    channel.AddPropagationLoss("ns3::LogDistancePropagationLossModel",
                               "Exponent",
                               DoubleValue(3.0),
                               "ReferenceDistance",
                               DoubleValue(1.0),
                               "ReferenceLoss",
                               DoubleValue(46.6777 + wallLossDb));
    Ptr<YansWifiChannel> wifiCh = channel.Create();

    YansWifiPhyHelper phy;
    phy.SetChannel(wifiCh);
    std::string chCfg = "{0, " + std::to_string(channelWidthMhz) + ", BAND_5GHZ, 0}";
    phy.Set("ChannelSettings", StringValue(chCfg));

    WifiHelper wifi;
    wifi.SetStandard(WIFI_STANDARD_80211ax);
    wifi.SetRemoteStationManager("ns3::IdealWifiManager");

    WifiMacHelper mac;
    Ssid ssid = Ssid("copa-wifi-bench");
    mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid));
    NetDeviceContainer staDevs = wifi.Install(phy, mac, staNodes);
    mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(ssid));
    NetDeviceContainer apDev = wifi.Install(phy, mac, apNode);

    MobilityHelper mob;
    Ptr<ListPositionAllocator> pos = CreateObject<ListPositionAllocator>();
    pos->Add(Vector(0.0, 0.0, 2.0));              // AP
    pos->Add(Vector(distanceM, 0.0, 1.0));        // Primary STA
    for (uint32_t i = 0; i < bgStas; i++)
    {
        double angle = 2.0 * M_PI * (i + 1) / (bgStas + 1);
        pos->Add(Vector(distanceM * std::cos(angle), distanceM * std::sin(angle), 1.0));
    }
    mob.SetPositionAllocator(pos);
    mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
    mob.Install(apNode);
    mob.Install(staNodes);

    InternetStackHelper internet;
    internet.Install(serverNode);
    internet.Install(apNode);
    internet.Install(staNodes);

    // Install configurable FifoQueueDisc on AP (downlink buffer) and primary STA (uplink buffer)
    // so per-AP / per-band (5GHz vs 2.4GHz) / per-cell queue sizes (`ap_queue_pkts`)
    // and handover queue flushes (`HARD_HO_FLUSH`) are dynamically enforced on Hop-1!
    uint32_t initDownQ = (!wirelessRows.empty() && wirelessRows[0].apQueuePkts > 0)
                             ? static_cast<uint32_t>(wirelessRows[0].apQueuePkts)
                             : 600U;
    uint32_t initUpQ = std::max(initDownQ / 2, 64U);
    TrafficControlHelper tchAp;
    tchAp.SetRootQueueDisc("ns3::FifoQueueDisc",
                           "MaxSize",
                           QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, std::max(initDownQ, 16U))));
    QueueDiscContainer apQdiscs = tchAp.Install(apDev);

    TrafficControlHelper tchSta;
    tchSta.SetRootQueueDisc("ns3::FifoQueueDisc",
                            "MaxSize",
                            QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, std::max(initUpQ, 16U))));
    QueueDiscContainer staQdiscs = tchSta.Install(staDevs.Get(0));

    Ipv4AddressHelper ipv4;
    ipv4.SetBase("10.1.1.0", "255.255.255.0");
    ipv4.Assign(bhDevs);
    ipv4.SetBase("10.1.2.0", "255.255.255.0");
    ipv4.Assign(apDev);
    Ipv4InterfaceContainer staIfaces = ipv4.Assign(staDevs);
    Ipv4GlobalRoutingHelper::PopulateRoutingTables();

    // Optional neighboring co-channel OBSS Wi-Fi networks (distinct SSIDs on the SAME YansWifiChannel)
    // to simulate multi-Wi-Fi apartment/office CCA contention and hidden-node/SINR collisions.
    // Installed after PopulateRoutingTables() so GlobalRouter does not confuse multiple BSS subnets
    // sharing one physical YansWifiChannel (each OBSS AP <-> STA pair communicates directly via L2).
    std::vector<Ptr<Application>> obssApps;
    if (obssAps > 0)
    {
        NodeContainer obssApNodes;
        NodeContainer obssStaNodes;
        obssApNodes.Create(obssAps);
        obssStaNodes.Create(obssAps);
        internet.Install(obssApNodes);
        internet.Install(obssStaNodes);

        MobilityHelper obssMob;
        Ptr<ListPositionAllocator> obssPos = CreateObject<ListPositionAllocator>();
        for (uint32_t i = 0; i < obssAps; i++)
        {
            double angle = 2.0 * M_PI * i / std::max(1U, obssAps) + 0.5;
            double rAp = 12.0 + 3.0 * (i % 3);
            obssPos->Add(Vector(rAp * std::cos(angle), rAp * std::sin(angle), 2.0));
        }
        for (uint32_t i = 0; i < obssAps; i++)
        {
            double angle = 2.0 * M_PI * i / std::max(1U, obssAps) + 0.5;
            double rSta = 9.0 + 3.0 * (i % 3);
            obssPos->Add(Vector(rSta * std::cos(angle), rSta * std::sin(angle), 1.0));
        }
        obssMob.SetPositionAllocator(obssPos);
        obssMob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        obssMob.Install(obssApNodes);
        obssMob.Install(obssStaNodes);

        for (uint32_t i = 0; i < obssAps; i++)
        {
            Ssid obssSsid = Ssid("obss-neighbor-" + std::to_string(i));
            mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(obssSsid));
            NetDeviceContainer oApDev = wifi.Install(phy, mac, obssApNodes.Get(i));
            mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(obssSsid));
            NetDeviceContainer oStaDev = wifi.Install(phy, mac, obssStaNodes.Get(i));

            std::string netBase = "10.2." + std::to_string(i + 1) + ".0";
            ipv4.SetBase(netBase.c_str(), "255.255.255.0");
            ipv4.Assign(oApDev);
            Ipv4InterfaceContainer oStaIface = ipv4.Assign(oStaDev);

            uint16_t oport = 7000 + i;
            PacketSinkHelper osink("ns3::UdpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), oport));
            ApplicationContainer osa = osink.Install(obssStaNodes.Get(i));
            osa.Start(Seconds(0.0));

            double initObssMbps = (!wirelessRows.empty())
                                      ? std::max(0.5, wirelessRows[0].busyLoad * obssMbpsEach * 2.0)
                                      : obssMbpsEach;
            OnOffHelper oon("ns3::UdpSocketFactory", InetSocketAddress(oStaIface.GetAddress(0), oport));
            oon.SetAttribute("OnTime", StringValue("ns3::ConstantRandomVariable[Constant=1]"));
            oon.SetAttribute("OffTime", StringValue("ns3::ConstantRandomVariable[Constant=0]"));
            oon.SetAttribute("DataRate", DataRateValue(DataRate(static_cast<uint64_t>(initObssMbps * 1e6))));
            oon.SetAttribute("PacketSize", UintegerValue(1200));
            ApplicationContainer ota = oon.Install(obssApNodes.Get(i));
            ota.Start(Seconds(0.15 + 0.03 * i));
            ota.Stop(Seconds(durS));
            obssApps.push_back(ota.Get(0));
        }
    }

    const uint16_t port = 5000;
    Ptr<PacketSink> bulkSink;
    Ptr<MortiseAppReceiver> appRx;
    uint64_t rxAtWarmup = 0;

    if (capacityProbe)
    {
        PacketSinkHelper sink("ns3::UdpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), port));
        ApplicationContainer sa = sink.Install(staNodes.Get(0));
        sa.Start(Seconds(0.0));
        bulkSink = DynamicCast<PacketSink>(sa.Get(0));

        OnOffHelper onoff("ns3::UdpSocketFactory", InetSocketAddress(staIfaces.GetAddress(0), port));
        onoff.SetAttribute("OnTime", StringValue("ns3::ConstantRandomVariable[Constant=1]"));
        onoff.SetAttribute("OffTime", StringValue("ns3::ConstantRandomVariable[Constant=0]"));
        onoff.SetAttribute("DataRate", DataRateValue(DataRate("600Mbps")));
        onoff.SetAttribute("PacketSize", UintegerValue(1400));
        ApplicationContainer ta = onoff.Install(serverNode.Get(0));
        ta.Start(Seconds(0.2));
        ta.Stop(Seconds(durS));
    }
    else if (appMode)
    {
        appRx = CreateObject<MortiseAppReceiver>();
        appRx->Setup(port, wkArr, wkSizes);
        staNodes.Get(0)->AddApplication(appRx);
        appRx->SetStartTime(Seconds(0.0));
        appRx->SetStopTime(Seconds(durS));

        Ptr<MortiseAppSender> appTx = CreateObject<MortiseAppSender>();
        appTx->Setup(InetSocketAddress(staIfaces.GetAddress(0), port), wkArr, wkSizes);
        serverNode.Get(0)->AddApplication(appTx);
        appTx->SetStartTime(Seconds(0.2));
        appTx->SetStopTime(Seconds(durS));

        Simulator::Schedule(Seconds(0.2) + MicroSeconds(1),
                            &ConfigureCc,
                            serverNode.Get(0)->GetId(),
                            cc,
                            jitterUs,
                            copaClockUs);
        Simulator::Schedule(Seconds(0.25), &ConnectSender, serverNode.Get(0)->GetId());
    }
    else
    {
        PacketSinkHelper sink("ns3::TcpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), port));
        ApplicationContainer sa = sink.Install(staNodes.Get(0));
        sa.Start(Seconds(0.0));
        bulkSink = DynamicCast<PacketSink>(sa.Get(0));

        BulkSendHelper bulk("ns3::TcpSocketFactory", InetSocketAddress(staIfaces.GetAddress(0), port));
        bulk.SetAttribute("MaxBytes", UintegerValue(0));
        ApplicationContainer ta = bulk.Install(serverNode.Get(0));
        ta.Start(Seconds(0.2));
        ta.Stop(Seconds(durS));

        Simulator::Schedule(Seconds(0.2) + MicroSeconds(1),
                            &ConfigureCc,
                            serverNode.Get(0)->GetId(),
                            cc,
                            jitterUs,
                            copaClockUs);
        Simulator::Schedule(Seconds(0.25), &ConnectSender, serverNode.Get(0)->GetId());
    }

    // Background competing Wi-Fi STAs (CSMA/CA contention)
    std::vector<Ptr<Application>> bgApps;
    for (uint32_t i = 0; i < bgStas && (bgMbpsEach > 0.0 || !wirelessRows.empty()); i++)
    {
        uint16_t bport = 6000 + i;
        PacketSinkHelper bs("ns3::UdpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), bport));
        ApplicationContainer bsa = bs.Install(staNodes.Get(1 + i));
        bsa.Start(Seconds(0.0));

        double initBgMbps = (!wirelessRows.empty())
                                ? std::max(0.1, wirelessRows[0].busyLoad * 180.0 / std::max(1U, bgStas))
                                : bgMbpsEach;
        OnOffHelper bo("ns3::UdpSocketFactory", InetSocketAddress(staIfaces.GetAddress(1 + i), bport));
        bo.SetAttribute("OnTime", StringValue("ns3::ConstantRandomVariable[Constant=1]"));
        bo.SetAttribute("OffTime", StringValue("ns3::ConstantRandomVariable[Constant=0]"));
        bo.SetAttribute("DataRate", DataRateValue(DataRate(static_cast<uint64_t>(initBgMbps * 1e6))));
        bo.SetAttribute("PacketSize", UintegerValue(1200));
        ApplicationContainer bta = bo.Install(serverNode.Get(0));
        bta.Start(Seconds(0.2 + 0.02 * i));
        bta.Stop(Seconds(durS));
        bgApps.push_back(bta.Get(0));
    }

    // Dynamic Hop-1 Wireless Mobility Trace replay schedule (`--wirelessTrace`):
    // Updates primary STA distance (from measured RSSI dBm), competing STA CSMA load (`busy_load`),
    // and per-AP/band/cell queue depth (`ap_queue_pkts`) + roaming hold (`ROAM_HOLD_*`) / flush (`HARD_HO_FLUSH`).
    if (!wirelessRows.empty())
    {
        Ptr<MobilityModel> staMob = staNodes.Get(0)->GetObject<MobilityModel>();
        Ptr<WifiNetDevice> staWifiDev = DynamicCast<WifiNetDevice>(staDevs.Get(0));
        Ptr<WifiPhy> staPhy = staWifiDev ? staWifiDev->GetPhy() : nullptr;
        Ptr<QueueDisc> apQd = apQdiscs.GetN() > 0 ? apQdiscs.Get(0) : nullptr;
        Ptr<QueueDisc> staQd = staQdiscs.GetN() > 0 ? staQdiscs.Get(0) : nullptr;

        for (const auto& r : wirelessRows)
        {
            if (r.timeS >= durS || r.event == "END") continue;
            Simulator::Schedule(Seconds(r.timeS), [staMob, staPhy, bgApps, bgStas, obssApps, obssMbpsEach, apQd, staQd, r]() {
                const bool isHardFlush = (r.event.find("HARD_") != std::string::npos);
                const bool isRoamHold = (r.event.find("HOLD") != std::string::npos);

                // 1. Cross-network / Cross-SSID hard handover: flush old AP & STA buffers immediately
                if (isHardFlush)
                {
                    if (apQd)
                    {
                        while (apQd->GetNPackets() > 0)
                        {
                            apQd->Dequeue();
                        }
                    }
                    if (staQd)
                    {
                        while (staQd->GetNPackets() > 0)
                        {
                            staQd->Dequeue();
                        }
                    }
                }

                // 2. Per-AP / Per-Band (5GHz vs 2.4GHz) / Per-Cell Dynamic Queue Resizing
                if (apQd && r.apQueuePkts > 0)
                {
                    uint32_t newMax = static_cast<uint32_t>(std::clamp<int64_t>(r.apQueuePkts, 16, 10000));
                    apQd->SetMaxSize(QueueSize(QueueSizeUnit::PACKETS, newMax));
                }
                if (staQd && r.apQueuePkts > 0)
                {
                    uint32_t newUpMax = static_cast<uint32_t>(std::clamp<int64_t>(r.apQueuePkts / 2, 16, 10000));
                    staQd->SetMaxSize(QueueSize(QueueSizeUnit::PACKETS, newUpMax));
                }

                // 3. Apply measured RSSI (dBm) to 802.11 log-distance (with brief 35ms edge hold on roam)
                auto applyRssi = [staMob](double rssiVal) {
                    double effRssi = std::clamp(rssiVal, -92.0, -35.0);
                    double distM = std::pow(10.0, std::max(0.0, (-30.6777 - effRssi) / 30.0));
                    distM = std::clamp(distM, 1.0, 85.0);
                    if (staMob)
                    {
                        staMob->SetPosition(Vector(distM, 0.0, 1.0));
                    }
                };

                if (isRoamHold)
                {
                    applyRssi(-90.0);
                    Simulator::Schedule(MilliSeconds(35), [applyRssi, r]() { applyRssi(r.rssiDbm); });
                }
                else
                {
                    applyRssi(r.rssiDbm);
                }

                // 4. Apply measured OBSS interference noise floor -> dynamic RxNoiseFigure (degrades SINR & MCS)
                if (staPhy)
                {
                    double effNoiseDbm = r.rssiDbm - r.sinrDb;
                    double extraInterferenceDb = std::clamp(effNoiseDbm - (-92.0), 0.0, 25.0);
                    staPhy->SetRxNoiseFigure(7.0 + extraInterferenceDb);
                }

                // 5. Update competing background STA & neighboring OBSS AP traffic for CSMA/CA contention
                double perStaMbps = std::max(0.1, r.busyLoad * 180.0 / std::max(1U, bgStas));
                for (const auto& app : bgApps)
                {
                    app->SetAttribute("DataRate",
                                      DataRateValue(DataRate(static_cast<uint64_t>(perStaMbps * 1e6))));
                }
                double perObssMbps = std::max(0.5, r.busyLoad * obssMbpsEach * 2.0);
                for (const auto& app : obssApps)
                {
                    app->SetAttribute("DataRate",
                                      DataRateValue(DataRate(static_cast<uint64_t>(perObssMbps * 1e6))));
                }
            });
        }
    }

    if (!appMode && bulkSink)
    {
        Simulator::Schedule(Seconds(warmupS), [&]() { rxAtWarmup = bulkSink->GetTotalRx(); });
    }

    FlowMonitorHelper flowmon;
    Ptr<FlowMonitor> monitor = flowmon.InstallAll();

    Simulator::Stop(Seconds(durS));
    Simulator::Run();

    monitor->CheckForLostPackets();
    Ptr<Ipv4FlowClassifier> classifier = DynamicCast<Ipv4FlowClassifier>(flowmon.GetClassifier());
    uint64_t txPkts = 0, rxPkts = 0, lostPkts = 0;
    for (const auto& kv : monitor->GetFlowStats())
    {
        Ipv4FlowClassifier::FiveTuple t = classifier->FindFlow(kv.first);
        if (t.destinationPort == port)
        {
            txPkts += kv.second.txPackets;
            rxPkts += kv.second.rxPackets;
            lostPkts += kv.second.lostPackets;
        }
    }

    const double measured = std::max(durS - (appMode ? 0.0 : warmupS), 1e-3);
    uint64_t rxBytes = appMode ? (appRx ? appRx->totalRx : 0ULL)
                               : (bulkSink ? (bulkSink->GetTotalRx() - rxAtWarmup) : 0ULL);
    double thrMbps = rxBytes * 8.0 / (measured * 1e6);
    double effCap = (capacityMbps > 1e-3) ? capacityMbps : thrMbps;
    double effBaseRtt = (baseRttMs > 1e-3) ? baseRttMs : (2.0 * serverDelayMs + 2.0);
    double minRtt = effBaseRtt;
    double rttAvg = effBaseRtt;
    if (!g_rttMs.empty())
    {
        minRtt = *std::min_element(g_rttMs.begin(), g_rttMs.end());
        double s = 0.0;
        for (double x : g_rttMs) s += x;
        rttAvg = s / g_rttMs.size();
        if (baseRttMs <= 1e-3)
        {
            effBaseRtt = minRtt;
        }
    }
    double qdAvg = std::max(rttAvg - effBaseRtt, 0.0);
    double qdP95 = std::max(Percentile(g_rttMs, 95) - effBaseRtt, 0.0);
    double dropRate = (txPkts > 0) ? static_cast<double>(lostPkts) / static_cast<double>(txPkts) : 0.0;
    double util = (effCap > 1e-6) ? std::min(thrMbps / effCap, 1.5) : 0.0;
    double estRtt = effBaseRtt + qdAvg;
    double utilPower = (estRtt > 1e-6) ? (util / (estRtt / 1000.0)) : 0.0;
    double normPower = utilPower * (effBaseRtt / 1000.0);
    double tputPower = (estRtt > 1e-6) ? (thrMbps / (estRtt / 1000.0)) : 0.0;

    std::ostringstream js;
    js << std::fixed << std::setprecision(6);
    js << "{\"duration_s\":" << measured
       << ",\"capacity_mbps\":" << effCap
       << ",\"throughput_mbps\":" << thrMbps
       << ",\"utilization\":" << util
       << ",\"qdelay_avg_ms\":" << qdAvg
       << ",\"qdelay_p95_ms\":" << qdP95
       << ",\"base_rtt_ms\":" << effBaseRtt
       << ",\"est_rtt_ms\":" << estRtt
       << ",\"util_power\":" << utilPower
       << ",\"norm_power\":" << normPower
       << ",\"tput_power\":" << tputPower
       << ",\"drop_rate\":" << dropRate
       << ",\"retrans_pkts\":" << g_retx
       << ",\"retrans_ratio\":" << ((rxPkts + g_retx > 0) ? (double)g_retx / (rxPkts + g_retx) : 0.0);
    if (appMode && appRx)
    {
        std::vector<double> rcts = appRx->rctsMs;
        double meanRct = 0.0, p50Rct = 0.0, p95Rct = 0.0, fctSlowdown = 0.0, mortiseQoe = 0.0;
        if (!rcts.empty())
        {
            double qoeSum = 0.0, logSdSum = 0.0;
            for (size_t i = 0; i < rcts.size(); i++)
            {
                meanRct += rcts[i];
                uint32_t sz = (i < wkSizes.size()) ? wkSizes[i] : 1448U;
                double rctS = std::max(rcts[i] / 1000.0, 1e-6);
                double rThr = (static_cast<double>(sz) * 8.0) / (rctS * 1e6);
                qoeSum += (rThr * 0.5) / std::max(rcts[i], 1.0) * 100.0;
                double idealMs = std::max(effBaseRtt, 1.0) +
                                 ((effCap > 1e-6) ? (static_cast<double>(sz) * 8.0 / (effCap * 1000.0)) : 0.0);
                logSdSum += std::log(std::max(rcts[i] / std::max(idealMs, 1e-3), 1.0));
            }
            meanRct /= rcts.size();
            mortiseQoe = qoeSum / rcts.size();
            fctSlowdown = std::exp(logSdSum / rcts.size());
            p50Rct = Percentile(rcts, 50);
            p95Rct = Percentile(rcts, 95);
        }
        js << ",\"requests\":" << rcts.size()
           << ",\"rct_mean_ms\":" << meanRct
           << ",\"rct_p50_ms\":" << p50Rct
           << ",\"rct_p95_ms\":" << p95Rct
           << ",\"fct_slowdown\":" << fctSlowdown
           << ",\"mortise_qoe\":" << mortiseQoe;
    }
    js << "}\n";
    std::cout << js.str() << std::flush;

    Simulator::Destroy();
    return 0;
}
