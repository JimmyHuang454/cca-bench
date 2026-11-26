#pragma once
#include "ns3/core-module.h"
#include <cstdint>
#include <string>
#include <vector>

namespace tracebench {
struct LinePoint { int64_t ms; double value; };
struct LineScenarioData {
    int64_t endMs{0};
    std::vector<LinePoint> upCapacity;
    std::vector<LinePoint> downCapacity;
    std::vector<LinePoint> upDelay;
    std::vector<LinePoint> downDelay;
};

/** One packet-delivery or drop batch inside a millisecond tick for Lines v2. */
struct LineV2SlotBatch {
    double count{0.0};    ///< Number of 1500-byte packet opportunities
    double delayMs{10.0}; ///< One-way propagation delay [ms] for delivered packets
    bool drop{false};     ///< True if delay == -1 (consume slots and drop packets)
};

/** All batches and steady-state fallback defined at a millisecond event timestamp in Lines v2. */
struct LineV2TickEvent {
    int64_t ms{0};
    std::vector<LineV2SlotBatch> exactBatches;  ///< Batches executed at exact tick == ms
    std::vector<LineV2SlotBatch> steadyBatches; ///< Non-drop batches repeated on (ms, next_ms)
    bool hasQueueUpdate{false};
    uint64_t queuePackets{0};                   ///< New queue capacity in 1500-byte packets
};

struct LineV2DirectionSchedule {
    int64_t endMs{0};
    bool hasExplicitDelay{false};
    bool hasExplicitQueue{false};
    uint64_t initialQueuePackets{0};
    std::vector<LineV2TickEvent> events;
    std::vector<LinePoint> effectiveCapacity; ///< Delivered capacity [pkts/ms] for integrals
    std::vector<LinePoint> effectiveDelay;    ///< Last valid delay [ms] for base RTT integrals
};

struct LineV2RadioEvent {
    int64_t ms{0};
    std::string tech{"WIFI"};
    std::string cellOrBssid{"AP_0"};
    double rssiDbm{-60.0};
    double rsrqDb{-3.0};
    double sinrDb{25.0};
    double busyLoad{0.05};
    double wanRttMs{18.0};
    bool isSoftHandover{false};
    bool isHardHandover{false};
};

struct LineV2ScenarioData {
    int64_t endMs{0};
    bool isHalfDuplex{false};
    bool isRadioMobility{false};
    LineV2DirectionSchedule up;
    LineV2DirectionSchedule down;
    std::vector<LineV2RadioEvent> radioEvents;
};

extern std::vector<LinePoint> g_upDelay, g_downDelay, g_upCapacity;
extern int64_t g_linePeriodMs;
double LineValue(const std::vector<LinePoint>& points, int64_t ms);
double PeriodicLineValue(const std::vector<LinePoint>& points, int64_t ms);
double LineIntegral(const std::vector<LinePoint>& points, double endMs, int64_t periodMs);
LineScenarioData ReadLineCsv(const std::string& file, double defaultDelayMs);
LineV2ScenarioData ReadLineV2Csv(const std::string& file, double defaultDelayMs);
double BaseRttNow();
}
