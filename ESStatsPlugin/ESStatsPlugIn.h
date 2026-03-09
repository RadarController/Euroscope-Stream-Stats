#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <EuroScopePlugIn.h>

#include <string>
#include <unordered_set>
#include <vector>
#include <ctime>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

class CESStatsPlugIn final : public EuroScopePlugIn::CPlugIn
{
public:
    CESStatsPlugIn();
    ~CESStatsPlugIn() override;

    void OnRadarTargetPositionUpdate(EuroScopePlugIn::CRadarTarget RadarTarget) override;
    void OnFlightPlanFlightPlanDataUpdate(EuroScopePlugIn::CFlightPlan FlightPlan) override;
    void OnFlightPlanDisconnect(EuroScopePlugIn::CFlightPlan FlightPlan) override;

private:
    void TickIfDue();
    void RecomputeCounts();

    // Publishes the stats to Mode-S Client via HTTP POST (localhost).
    void PublishToModeSClient();

    // Background worker so EuroScope's UI thread never blocks on localhost.
    void HttpWorker();
    void QueuePublish(std::string json);

    bool IsAssumedByMe(const EuroScopePlugIn::CFlightPlan& fp) const;

private:
    int m_assumedNow = 0;
    int m_handledSession = 0;
    std::vector<std::string> m_assumedList;

    std::unordered_set<std::string> m_countedCallsigns;
    std::time_t m_lastTick = 0;

    // --- Background HTTP publisher (non-blocking for EuroScope) ------------
    std::thread m_httpThread;
    std::atomic<bool> m_httpStop{ false };
    std::mutex m_httpMutex;
    std::condition_variable m_httpCv;
    std::string m_pendingJson;
    bool m_hasPending = false;
};
