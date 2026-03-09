#include "ESStatsPlugIn.h"

#include <algorithm>
#include <sstream>
#include <chrono>

#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

static std::string ToUpper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
        [](unsigned char c) { return (char)std::toupper(c); });
    return s;
}

// Minimal WinHTTP JSON POST to localhost
static bool PostJsonLocalhost(int port, const wchar_t* path, const std::string& jsonBody)
{
    HINTERNET hSession = WinHttpOpen(L"ESStats/1.0",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);

    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", (INTERNET_PORT)port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect,
        L"POST",
        path,
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0);

    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    WinHttpSetTimeouts(hRequest, 2000, 2000, 2000, 2000);

    const wchar_t* hdrs = L"Content-Type: application/json\r\n";
    const DWORD hdrsLen = (DWORD)-1L;

    BOOL ok = WinHttpSendRequest(
        hRequest,
        hdrs,
        hdrsLen,
        (LPVOID)jsonBody.data(),
        (DWORD)jsonBody.size(),
        (DWORD)jsonBody.size(),
        0);

    if (ok) {
        ok = WinHttpReceiveResponse(hRequest, nullptr);
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    return ok == TRUE;
}

CESStatsPlugIn::CESStatsPlugIn()
    : EuroScopePlugIn::CPlugIn(
        EuroScopePlugIn::COMPATIBILITY_CODE,
        "ESStats -> Mode-S Client (/api/euroscope)",
        "2.0.0",
        "ChatRadarController",
        "Posts assumed_now + handled_session into Mode-S Client over localhost")
{
}

void CESStatsPlugIn::OnRadarTargetPositionUpdate(EuroScopePlugIn::CRadarTarget /*RadarTarget*/)
{
    TickIfDue();
}

void CESStatsPlugIn::OnFlightPlanFlightPlanDataUpdate(EuroScopePlugIn::CFlightPlan /*FlightPlan*/)
{
    TickIfDue();
}

void CESStatsPlugIn::OnFlightPlanDisconnect(EuroScopePlugIn::CFlightPlan /*FlightPlan*/)
{
    TickIfDue();
}

void CESStatsPlugIn::TickIfDue()
{
    const std::time_t now = std::time(nullptr);
    if (now == m_lastTick) return; // 1Hz
    m_lastTick = now;

    RecomputeCounts();
    PublishToModeSClient();
}

bool CESStatsPlugIn::IsAssumedByMe(const EuroScopePlugIn::CFlightPlan& fp) const
{
    const int st = fp.GetState();
    if (st != EuroScopePlugIn::FLIGHT_PLAN_STATE_ASSUMED)
        return false;

    return fp.GetTrackingControllerIsMe();
}

void CESStatsPlugIn::RecomputeCounts()
{
    int assumed = 0;

    for (EuroScopePlugIn::CFlightPlan fp = FlightPlanSelectFirst();
        fp.IsValid();
        fp = FlightPlanSelectNext(fp))
    {
        if (!fp.IsValid()) continue;

        if (IsAssumedByMe(fp))
        {
            assumed++;

            const char* cs = fp.GetCallsign();
            std::string callsign = ToUpper(cs ? std::string(cs) : std::string());

            if (!callsign.empty() && m_countedCallsigns.insert(callsign).second)
                m_handledSession++;
        }
    }

    m_assumedNow = assumed;
}

void CESStatsPlugIn::PublishToModeSClient()
{
    // Epoch ms for freshness checks in Mode-S Client
    const uint64_t ts_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();

    std::ostringstream ss;
    ss << "{"
       << "\"assumed_now\":" << m_assumedNow << ","
       << "\"handled_session\":" << m_handledSession << ","
       << "\"ts_ms\":" << ts_ms
       << "}";

    // Mode-S Client default listen port in your app
    (void)PostJsonLocalhost(17845, L"/api/euroscope", ss.str());
}
