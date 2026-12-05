#pragma once

#include "hd-parser.h"

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <vector>

namespace benchforccas
{

static constexpr uint32_t TLS13_CLIENT_HELLO_BYTES = 517U;
static constexpr uint32_t TLS13_CLIENT_FINISHED_BYTES = 64U;
// TLS 1.3 TLSCiphertext record header (5 B) + inner content type (1 B) + AEAD tag (16 B)
static constexpr uint32_t TLS13_RECORD_OVERHEAD_BYTES = 22U;
// TLS 1.2: 2-RTT before app data (Flight 2 ClientKeyExchange+CCS+Finished & Server NST+CCS+Finished)
static constexpr uint32_t TLS12_CLIENT_FLIGHT2_BYTES = 192U;
static constexpr uint32_t TLS12_SERVER_FLIGHT2_BYTES = 256U;
// TLS 1.2 AES-GCM record header (5 B) + explicit nonce (8 B) + AEAD tag (16 B)
static constexpr uint32_t TLS12_RECORD_OVERHEAD_BYTES = 29U;
static constexpr uint32_t TLS_HDR_WIRE_BYTES = 16U;

struct TlsObjectSpec
{
    uint32_t offsetMs{0};
    uint32_t appBytes{0};
    bool isFirst{false};
};

struct TlsSessionSpec
{
    uint32_t sessionId{0};
    double startS{0.2};
    uint32_t tlsVersion{13U};
    uint32_t clientHelloBytes{TLS13_CLIENT_HELLO_BYTES};
    uint32_t serverFlightBytes{3840U};
    std::vector<TlsObjectSpec> objects;
};

inline uint32_t
TlsWireBytesForObject(uint32_t appBytes,
                      uint32_t maxRecordBytes,
                      uint32_t tlsVersion,
                      uint64_t& outRecords)
{
    const uint32_t recLimit = std::max(512U, maxRecordBytes);
    const uint32_t recs = std::max(1U, (appBytes + recLimit - 1U) / recLimit);
    const uint32_t recOh =
        (tlsVersion == 12U) ? TLS12_RECORD_OVERHEAD_BYTES : TLS13_RECORD_OVERHEAD_BYTES;
    outRecords += static_cast<uint64_t>(recs);
    return appBytes + recs * recOh;
}

inline double
ComputeMixedBaseRttAtMs(const std::vector<MixedHopTrace>& hops,
                        bool loop,
                        double startMs,
                        double phaseFrac)
{
    if (hops.empty())
    {
        return 1.0;
    }
    const int64_t t0 = std::max<int64_t>(0, static_cast<int64_t>(std::floor(startMs)));
    double rttMs = 0.0;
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
        rttMs += dU + dD;
    }
    return std::max(0.1, rttMs);
}

inline std::vector<TlsSessionSpec>
GenerateTlsSessions(double durationS, uint32_t seed, uint32_t certBytes, uint32_t tlsVersion = 13U)
{
    std::vector<TlsSessionSpec> sessions;
    std::mt19937 rng(seed ^ 0x544C5331U);
    auto randRange = [&](uint32_t lo, uint32_t hi) -> uint32_t {
        std::uniform_int_distribution<uint32_t> dist(lo, hi);
        return dist(rng);
    };
    auto randDouble = [&](double lo, double hi) -> double {
        std::uniform_real_distribution<double> dist(lo, hi);
        return dist(rng);
    };

    const uint32_t ver = (tlsVersion == 12U) ? 12U : 13U;
    const uint32_t serverFlight = std::max(1024U, certBytes);
    double t = 0.2;
    uint32_t sid = 1;
    while (t + 0.6 < durationS)
    {
        // 1. Primary HTTPS origin TLS 1.2/1.3 connection (HTML wave + multiplexed CSS/JS/API wave)
        TlsSessionSpec mainSpec;
        mainSpec.sessionId = sid++;
        mainSpec.startS = t;
        mainSpec.tlsVersion = ver;
        mainSpec.clientHelloBytes = TLS13_CLIENT_HELLO_BYTES;
        mainSpec.serverFlightBytes = serverFlight;
        mainSpec.objects.push_back(TlsObjectSpec{0U, randRange(18, 36) * 1024U, true});
        mainSpec.objects.push_back(TlsObjectSpec{30U, randRange(32, 72) * 1024U, false});
        mainSpec.objects.push_back(TlsObjectSpec{30U, randRange(48, 96) * 1024U, false});
        mainSpec.objects.push_back(TlsObjectSpec{30U, randRange(100, 220) * 1024U, false});
        mainSpec.objects.push_back(TlsObjectSpec{30U, randRange(100, 220) * 1024U, false});
        for (int k = 0; k < 3; ++k)
        {
            mainSpec.objects.push_back(TlsObjectSpec{30U, randRange(4, 16) * 1024U, false});
        }
        sessions.push_back(std::move(mainSpec));

        // 2. Concurrent CDN origin TLS connection (+40 ms after page load starts)
        if (t + 0.65 < durationS)
        {
            TlsSessionSpec cdnSpec;
            cdnSpec.sessionId = sid++;
            cdnSpec.startS = t + 0.04;
            cdnSpec.tlsVersion = ver;
            cdnSpec.clientHelloBytes = TLS13_CLIENT_HELLO_BYTES;
            cdnSpec.serverFlightBytes = serverFlight;
            cdnSpec.objects.push_back(TlsObjectSpec{0U, randRange(240, 720) * 1024U, true});
            cdnSpec.objects.push_back(TlsObjectSpec{20U, randRange(64, 160) * 1024U, false});
            cdnSpec.objects.push_back(TlsObjectSpec{20U, randRange(64, 160) * 1024U, false});
            sessions.push_back(std::move(cdnSpec));
        }

        t += randDouble(1.8, 2.6);
    }
    return sessions;
}

struct TlsLedger
{
    struct PendingObj
    {
        uint64_t endAppWireByte{0};
        uint32_t wireBytes{0};
        double submitS{0.0};
        bool isFirst{false};
        uint32_t hsWireBytes{0};
    };

    struct SessionRecordState
    {
        bool initialized{false};
        uint64_t submittedAppWireBytes{TLS13_CLIENT_FINISHED_BYTES};
        std::deque<PendingObj> pending;
    };

    const std::vector<MixedHopTrace>* hops{nullptr};
    bool loopTrace{true};
    double phaseFrac{0.0};
    double warmupS{1.0};
    uint32_t tlsRecordBytes{16384U};
    uint32_t tlsVersion{13U};

    std::map<uint32_t, SessionRecordState> sessions;
    std::vector<double> hsMs;
    std::vector<double> rctMs;
    std::vector<double> rctSlowdown;
    uint64_t totalRecords{0};
    uint64_t totalWireBytes{0};
    uint64_t totalOverheadBytes{0};

    void RecordHandshakeComplete(double startS, ns3::Time now)
    {
        if (startS >= warmupS)
        {
            const double elapsedMs = std::max(0.1, (now.GetSeconds() - startS) * 1e3);
            hsMs.push_back(elapsedMs);
        }
    }

    uint32_t RecordObjectSubmit(uint32_t sessionId,
                                uint32_t appBytes,
                                double submitS,
                                bool isFirst,
                                uint32_t hsWireBytes)
    {
        uint64_t recs = 0;
        const uint32_t wireBytes =
            TlsWireBytesForObject(appBytes, tlsRecordBytes, tlsVersion, recs);
        auto& st = sessions[sessionId];
        if (!st.initialized)
        {
            st.initialized = true;
            st.submittedAppWireBytes =
                (tlsVersion == 12U) ? 0ULL : TLS13_CLIENT_FINISHED_BYTES;
        }
        st.submittedAppWireBytes += static_cast<uint64_t>(wireBytes);
        st.pending.push_back(PendingObj{
            st.submittedAppWireBytes,
            wireBytes,
            submitS,
            isFirst,
            hsWireBytes,
        });

        if (submitS >= warmupS)
        {
            totalRecords += recs;
            totalWireBytes += static_cast<uint64_t>(wireBytes);
            totalOverheadBytes += static_cast<uint64_t>(wireBytes - appBytes);
        }
        return wireBytes;
    }

    void OnSessionAppBytes(uint32_t sessionId, uint64_t rxAppWireBytes, ns3::Time now)
    {
        auto it = sessions.find(sessionId);
        if (it == sessions.end())
        {
            return;
        }
        auto& q = it->second.pending;
        while (!q.empty() && rxAppWireBytes >= q.front().endAppWireByte)
        {
            const PendingObj& obj = q.front();
            if (obj.submitS >= warmupS)
            {
                const double actualMs = std::max(0.1, (now.GetSeconds() - obj.submitS) * 1e3);
                rctMs.push_back(actualMs);
                if (hops)
                {
                    double idealMs = 0.1;
                    if (obj.isFirst)
                    {
                        // TCP SYN + TLS 1.3 (1-RTT -> +1 RTT) or TLS 1.2 (2-RTT -> +2 RTTs)
                        const double extraTlsRtts = (tlsVersion == 12U) ? 2.0 : 1.0;
                        idealMs = ComputeMixedOracleIdealFctMs(
                                      *hops,
                                      loopTrace,
                                      true,
                                      obj.submitS * 1e3,
                                      obj.hsWireBytes + obj.wireBytes,
                                      phaseFrac) +
                                  extraTlsRtts * ComputeMixedBaseRttAtMs(
                                                     *hops, loopTrace, obj.submitS * 1e3, phaseFrac);
                    }
                    else
                    {
                        idealMs = ComputeMixedOracleIdealFctMs(
                            *hops,
                            loopTrace,
                            false,
                            obj.submitS * 1e3,
                            obj.wireBytes,
                            phaseFrac);
                    }
                    rctSlowdown.push_back(std::max(1.0, actualMs / std::max(0.1, idealMs)));
                }
            }
            q.pop_front();
        }
    }
};

class TlsSessionClient : public ns3::Application
{
  public:
    using AttachStatsFn = std::function<void(ns3::Ptr<ns3::Socket>)>;

    void Setup(ns3::Address peer,
               std::vector<TlsSessionSpec> specs,
               ns3::Time stopTime,
               TlsLedger* ledger,
               AttachStatsFn attachStats)
    {
        m_peer = peer;
        m_specs = std::move(specs);
        m_stopTime = stopTime;
        m_ledger = ledger;
        m_attachStats = std::move(attachStats);
    }

  private:
    struct ConnState
    {
        TlsSessionSpec spec;
        std::vector<uint8_t> chBuf;
        size_t chSent{0};
        bool connected{false};
        bool chQueued{false};
        bool flight2Sent{false};
        bool hsDone{false};
        uint64_t rxServerBytes{0};
        uint64_t pendingWireBytes{0};
    };

    void StartApplication() override
    {
        const double nowS = ns3::Simulator::Now().GetSeconds();
        const double stopS = m_stopTime.GetSeconds();
        for (const auto& sp : m_specs)
        {
            if (sp.startS + 0.15 >= stopS)
            {
                continue;
            }
            const double delayS = std::max(0.0, sp.startS - nowS);
            m_events.push_back(ns3::Simulator::Schedule(ns3::Seconds(delayS),
                                                        &TlsSessionClient::StartSession,
                                                        this,
                                                        sp));
        }
    }

    void StopApplication() override
    {
        for (auto& ev : m_events)
        {
            if (ev.IsPending())
            {
                ns3::Simulator::Cancel(ev);
            }
        }
        m_events.clear();
        for (auto& s : m_sockets)
        {
            if (s)
            {
                s->Close();
            }
        }
        m_states.clear();
        m_sockets.clear();
    }

    static void WriteU32Le(uint8_t* dst, uint32_t v)
    {
        dst[0] = static_cast<uint8_t>(v & 0xFFU);
        dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
        dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
        dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
    }

    void StartSession(TlsSessionSpec sp)
    {
        if (ns3::Simulator::Now() + ns3::MilliSeconds(100) >= m_stopTime)
        {
            return;
        }
        ns3::Ptr<ns3::Socket> sock =
            ns3::Socket::CreateSocket(GetNode(), ns3::TcpSocketFactory::GetTypeId());
        if (m_attachStats)
        {
            m_attachStats(sock);
        }

        ConnState st;
        st.spec = std::move(sp);
        st.chBuf.assign(std::max<uint32_t>(TLS_HDR_WIRE_BYTES, st.spec.clientHelloBytes), 0);
        WriteU32Le(st.chBuf.data(), st.spec.sessionId);
        WriteU32Le(st.chBuf.data() + 4, static_cast<uint32_t>(st.chBuf.size()));
        WriteU32Le(st.chBuf.data() + 8, st.spec.serverFlightBytes);
        WriteU32Le(st.chBuf.data() + 12, st.spec.tlsVersion);

        m_sockets.push_back(sock);
        m_states[ns3::PeekPointer(sock)] = std::move(st);

        sock->SetConnectCallback(
            ns3::MakeCallback(&TlsSessionClient::OnConnectOk, this),
            ns3::MakeNullCallback<void, ns3::Ptr<ns3::Socket>>());
        sock->SetSendCallback(ns3::MakeCallback(&TlsSessionClient::OnSendSpace, this));
        sock->SetRecvCallback(ns3::MakeCallback(&TlsSessionClient::OnRecv, this));
        sock->Connect(m_peer);
    }

    void OnConnectOk(ns3::Ptr<ns3::Socket> sock)
    {
        auto it = m_states.find(ns3::PeekPointer(sock));
        if (it == m_states.end())
        {
            return;
        }
        it->second.connected = true;
        it->second.chQueued = true;
        PumpSocket(sock, it->second);
    }

    void OnRecv(ns3::Ptr<ns3::Socket> sock)
    {
        auto it = m_states.find(ns3::PeekPointer(sock));
        if (it == m_states.end())
        {
            ns3::Ptr<ns3::Packet> p;
            while ((p = sock->Recv()) && p->GetSize() > 0) {}
            return;
        }
        ConnState& st = it->second;
        ns3::Ptr<ns3::Packet> p;
        while ((p = sock->Recv()) && p->GetSize() > 0)
        {
            st.rxServerBytes += p->GetSize();
        }
        if (st.spec.tlsVersion == 12U)
        {
            if (!st.flight2Sent && st.rxServerBytes >= st.spec.serverFlightBytes)
            {
                st.flight2Sent = true;
                st.pendingWireBytes += TLS12_CLIENT_FLIGHT2_BYTES;
                PumpSocket(sock, st);
            }
            if (!st.hsDone && st.flight2Sent &&
                st.rxServerBytes >= st.spec.serverFlightBytes + TLS12_SERVER_FLIGHT2_BYTES)
            {
                st.hsDone = true;
                const ns3::Time now = ns3::Simulator::Now();
                if (m_ledger)
                {
                    m_ledger->RecordHandshakeComplete(st.spec.startS, now);
                }
                const uint32_t hsWire = static_cast<uint32_t>(st.chBuf.size()) +
                                        st.spec.serverFlightBytes + TLS12_CLIENT_FLIGHT2_BYTES +
                                        TLS12_SERVER_FLIGHT2_BYTES;
                for (size_t i = 0; i < st.spec.objects.size(); ++i)
                {
                    const TlsObjectSpec& obj = st.spec.objects[i];
                    if (obj.offsetMs == 0)
                    {
                        const double submitS = obj.isFirst ? st.spec.startS : now.GetSeconds();
                        st.pendingWireBytes += m_ledger
                                                   ? m_ledger->RecordObjectSubmit(
                                                         st.spec.sessionId,
                                                         obj.appBytes,
                                                         submitS,
                                                         obj.isFirst,
                                                         hsWire)
                                                   : obj.appBytes;
                    }
                    else
                    {
                        const ns3::Time fireAt = now + ns3::MilliSeconds(obj.offsetMs);
                        if (fireAt + ns3::MilliSeconds(50) < m_stopTime)
                        {
                            m_events.push_back(ns3::Simulator::Schedule(
                                ns3::MilliSeconds(obj.offsetMs),
                                &TlsSessionClient::SubmitFollowupObject,
                                this,
                                sock,
                                obj.appBytes));
                        }
                    }
                }
                PumpSocket(sock, st);
            }
            return;
        }
        if (!st.hsDone && st.rxServerBytes >= st.spec.serverFlightBytes)
        {
            st.hsDone = true;
            const ns3::Time now = ns3::Simulator::Now();
            if (m_ledger)
            {
                m_ledger->RecordHandshakeComplete(st.spec.startS, now);
            }
            st.pendingWireBytes += TLS13_CLIENT_FINISHED_BYTES;
            const uint32_t hsWire = static_cast<uint32_t>(st.chBuf.size()) +
                                    st.spec.serverFlightBytes + TLS13_CLIENT_FINISHED_BYTES;

            for (size_t i = 0; i < st.spec.objects.size(); ++i)
            {
                const TlsObjectSpec& obj = st.spec.objects[i];
                if (obj.offsetMs == 0)
                {
                    const double submitS = obj.isFirst ? st.spec.startS : now.GetSeconds();
                    if (m_ledger)
                    {
                        st.pendingWireBytes += m_ledger->RecordObjectSubmit(
                            st.spec.sessionId, obj.appBytes, submitS, obj.isFirst, hsWire);
                    }
                    else
                    {
                        st.pendingWireBytes += obj.appBytes;
                    }
                }
                else
                {
                    const ns3::Time fireAt = now + ns3::MilliSeconds(obj.offsetMs);
                    if (fireAt + ns3::MilliSeconds(50) < m_stopTime)
                    {
                        m_events.push_back(ns3::Simulator::Schedule(
                            ns3::MilliSeconds(obj.offsetMs),
                            &TlsSessionClient::SubmitFollowupObject,
                            this,
                            sock,
                            obj.appBytes));
                    }
                }
            }
            PumpSocket(sock, st);
        }
    }

    void SubmitFollowupObject(ns3::Ptr<ns3::Socket> sock, uint32_t appBytes)
    {
        auto it = m_states.find(ns3::PeekPointer(sock));
        if (it == m_states.end() || ns3::Simulator::Now() + ns3::MilliSeconds(50) >= m_stopTime)
        {
            return;
        }
        ConnState& st = it->second;
        if (m_ledger)
        {
            st.pendingWireBytes += m_ledger->RecordObjectSubmit(
                st.spec.sessionId,
                appBytes,
                ns3::Simulator::Now().GetSeconds(),
                false,
                0);
        }
        else
        {
            st.pendingWireBytes += appBytes;
        }
        PumpSocket(sock, st);
    }

    void OnSendSpace(ns3::Ptr<ns3::Socket> sock, uint32_t)
    {
        auto it = m_states.find(ns3::PeekPointer(sock));
        if (it != m_states.end())
        {
            PumpSocket(sock, it->second);
        }
    }

    void PumpSocket(ns3::Ptr<ns3::Socket> sock, ConnState& st)
    {
        if (!st.connected)
        {
            return;
        }
        while (st.chQueued && st.chSent < st.chBuf.size() && sock->GetTxAvailable() > 0)
        {
            const uint32_t avail = sock->GetTxAvailable();
            const uint32_t rem = static_cast<uint32_t>(st.chBuf.size() - st.chSent);
            const uint32_t chunk = std::min(avail, rem);
            ns3::Ptr<ns3::Packet> pkt = ns3::Create<ns3::Packet>(st.chBuf.data() + st.chSent, chunk);
            const int sent = sock->Send(pkt);
            if (sent <= 0)
            {
                return;
            }
            st.chSent += static_cast<size_t>(sent);
        }
        if (st.chSent < st.chBuf.size())
        {
            return;
        }
        while (st.pendingWireBytes > 0 && sock->GetTxAvailable() > 0)
        {
            const uint32_t avail = sock->GetTxAvailable();
            const uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(st.pendingWireBytes, std::min<uint32_t>(avail, 65536U)));
            const int sent = sock->Send(ns3::Create<ns3::Packet>(chunk));
            if (sent <= 0)
            {
                break;
            }
            st.pendingWireBytes -= static_cast<uint64_t>(sent);
        }
    }

    ns3::Address m_peer;
    std::vector<TlsSessionSpec> m_specs;
    ns3::Time m_stopTime{ns3::Seconds(25)};
    TlsLedger* m_ledger{nullptr};
    AttachStatsFn m_attachStats;
    std::vector<ns3::EventId> m_events;
    std::vector<ns3::Ptr<ns3::Socket>> m_sockets;
    std::map<ns3::Socket*, ConnState> m_states;
};

class TlsSessionServer : public ns3::Application
{
  public:
    void Setup(uint16_t port, double warmupS, TlsLedger* ledger)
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
    struct ConnState
    {
        uint8_t hdrBuf[TLS_HDR_WIRE_BYTES]{};
        size_t hdrBytes{0};
        uint32_t sessionId{0};
        uint32_t clientHelloBytes{TLS13_CLIENT_HELLO_BYTES};
        uint32_t serverFlightBytes{3840U};
        uint32_t tlsVersion{13U};
        bool hdrParsed{false};
        bool serverReplied{false};
        bool serverFlight2Replied{false};
        uint64_t txRemaining{0};
        uint64_t rxTotalBytes{0};
    };

    static uint32_t ReadU32Le(const uint8_t* src)
    {
        return static_cast<uint32_t>(src[0]) |
               (static_cast<uint32_t>(src[1]) << 8) |
               (static_cast<uint32_t>(src[2]) << 16) |
               (static_cast<uint32_t>(src[3]) << 24);
    }

    void StartApplication() override
    {
        m_listen = ns3::Socket::CreateSocket(GetNode(), ns3::TcpSocketFactory::GetTypeId());
        m_listen->Bind(ns3::InetSocketAddress(ns3::Ipv4Address::GetAny(), m_port));
        m_listen->Listen();
        m_listen->SetAcceptCallback(
            ns3::MakeNullCallback<bool, ns3::Ptr<ns3::Socket>, const ns3::Address&>(),
            ns3::MakeCallback(&TlsSessionServer::OnAccept, this));
    }

    void StopApplication() override
    {
        for (auto& s : m_conns)
        {
            if (s)
            {
                s->Close();
            }
        }
        m_conns.clear();
        m_states.clear();
        if (m_listen)
        {
            m_listen->Close();
        }
    }

    void OnAccept(ns3::Ptr<ns3::Socket> s, const ns3::Address&)
    {
        m_conns.push_back(s);
        m_states[ns3::PeekPointer(s)] = ConnState{};
        s->SetRecvCallback(ns3::MakeCallback(&TlsSessionServer::OnRead, this));
        s->SetSendCallback(ns3::MakeCallback(&TlsSessionServer::OnSendSpace, this));
    }

    void OnSendSpace(ns3::Ptr<ns3::Socket> s, uint32_t)
    {
        auto it = m_states.find(ns3::PeekPointer(s));
        if (it != m_states.end())
        {
            PumpServerReply(s, it->second);
        }
    }

    void PumpServerReply(ns3::Ptr<ns3::Socket> s, ConnState& st)
    {
        while (st.txRemaining > 0 && s->GetTxAvailable() > 0)
        {
            const uint32_t avail = s->GetTxAvailable();
            const uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(st.txRemaining, std::min<uint32_t>(avail, 65536U)));
            const int sent = s->Send(ns3::Create<ns3::Packet>(chunk));
            if (sent <= 0)
            {
                break;
            }
            st.txRemaining -= static_cast<uint64_t>(sent);
        }
    }

    void OnRead(ns3::Ptr<ns3::Socket> s)
    {
        auto it = m_states.find(ns3::PeekPointer(s));
        if (it == m_states.end())
        {
            ns3::Ptr<ns3::Packet> p;
            while ((p = s->Recv()) && p->GetSize() > 0) {}
            return;
        }
        ConnState& st = it->second;
        ns3::Ptr<ns3::Packet> p;
        while ((p = s->Recv()) && p->GetSize() > 0)
        {
            const uint32_t pktLen = p->GetSize();
            m_totalRx += pktLen;
            if (st.hdrBytes < TLS_HDR_WIRE_BYTES)
            {
                uint8_t tmp[65536];
                const uint32_t copyLen = std::min<uint32_t>(pktLen, sizeof(tmp));
                p->CopyData(tmp, copyLen);
                const size_t take = std::min<size_t>(
                    TLS_HDR_WIRE_BYTES - st.hdrBytes, static_cast<size_t>(copyLen));
                for (size_t i = 0; i < take; ++i)
                {
                    st.hdrBuf[st.hdrBytes + i] = tmp[i];
                }
                st.hdrBytes += take;
                if (st.hdrBytes == TLS_HDR_WIRE_BYTES && !st.hdrParsed)
                {
                    st.hdrParsed = true;
                    st.sessionId = ReadU32Le(st.hdrBuf);
                    st.clientHelloBytes = std::max(TLS_HDR_WIRE_BYTES, ReadU32Le(st.hdrBuf + 4));
                    st.serverFlightBytes = std::max(256U, ReadU32Le(st.hdrBuf + 8));
                    const uint32_t ver = ReadU32Le(st.hdrBuf + 12);
                    st.tlsVersion = (ver == 12U) ? 12U : 13U;
                }
            }
            st.rxTotalBytes += pktLen;
        }

        if (st.hdrParsed && !st.serverReplied && st.rxTotalBytes >= st.clientHelloBytes)
        {
            st.serverReplied = true;
            st.txRemaining += st.serverFlightBytes;
            PumpServerReply(s, st);
        }
        if (st.hdrParsed && st.tlsVersion == 12U)
        {
            const uint64_t c2Threshold =
                static_cast<uint64_t>(st.clientHelloBytes) + TLS12_CLIENT_FLIGHT2_BYTES;
            if (!st.serverFlight2Replied && st.rxTotalBytes >= c2Threshold)
            {
                st.serverFlight2Replied = true;
                st.txRemaining += TLS12_SERVER_FLIGHT2_BYTES;
                PumpServerReply(s, st);
            }
            if (st.rxTotalBytes > c2Threshold && m_ledger)
            {
                m_ledger->OnSessionAppBytes(
                    st.sessionId,
                    st.rxTotalBytes - c2Threshold,
                    ns3::Simulator::Now());
            }
            return;
        }
        if (st.hdrParsed && st.rxTotalBytes > st.clientHelloBytes && m_ledger)
        {
            m_ledger->OnSessionAppBytes(
                st.sessionId,
                st.rxTotalBytes - st.clientHelloBytes,
                ns3::Simulator::Now());
        }
    }

    uint16_t m_port{5005};
    double m_warmupS{1.0};
    TlsLedger* m_ledger{nullptr};
    ns3::Ptr<ns3::Socket> m_listen;
    std::vector<ns3::Ptr<ns3::Socket>> m_conns;
    std::map<ns3::Socket*, ConnState> m_states;
    uint64_t m_totalRx{0};
    uint64_t m_warmupRx{0};
};

} // namespace benchforccas
