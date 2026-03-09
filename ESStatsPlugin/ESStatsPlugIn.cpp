#include "ESStatsPlugIn.h"

#include <algorithm>
#include <sstream>
#include <chrono>
#include <cstdio>
#include <cmath>

#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

static std::string ToUpper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
        [](unsigned char c) { return (char)std::toupper(c); });
    return s;
}


static std::string JsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[7];
                snprintf(buf, sizeof(buf), "\\u%04X", (unsigned)c);
                out += buf;
            }
            else out += (char)c;
        }
    }
    return out;
}

static bool RunwayNameMatches(const std::string& endName, const std::string& active)
{
    if (active.empty()) return true;
    const std::string a = ToUpper(active);
    const std::string e = ToUpper(endName);
    if (a == e) return true;
    // Allow matching "23" to "23R"/"23L" and vice-versa
    if (e.rfind(a, 0) == 0) return true; // end starts with active
    if (a.rfind(e, 0) == 0) return true; // active starts with end
    return false;
}


// --- Geo helpers (WGS84, good-enough for overlay scoring) --------------------
static constexpr double kEarthRadiusNm = 3440.065; // nautical miles

static double Deg2Rad(double d) { return d * 3.14159265358979323846 / 180.0; }
static double Rad2Deg(double r) { return r * 180.0 / 3.14159265358979323846; }

// Some EuroScopePlugIn.h variants don't expose CPosition::IsValid().
// Treat (0,0) as invalid since CPosition default-constructs to 0.
static bool PosLooksValid(const EuroScopePlugIn::CPosition& p) {
    return (std::fabs(p.m_Latitude) > 1e-9) || (std::fabs(p.m_Longitude) > 1e-9);
}

static double AngleDiffDeg(double a, double b)
{
    // smallest signed difference a-b in degrees (-180..180]
    double d = std::fmod(a - b, 360.0);
    if (d <= -180.0) d += 360.0;
    if (d > 180.0) d -= 360.0;
    return d;
}

static double HaversineNm(const EuroScopePlugIn::CPosition& a, const EuroScopePlugIn::CPosition& b)
{
    const double lat1 = Deg2Rad(a.m_Latitude);
    const double lon1 = Deg2Rad(a.m_Longitude);
    const double lat2 = Deg2Rad(b.m_Latitude);
    const double lon2 = Deg2Rad(b.m_Longitude);

    const double dlat = lat2 - lat1;
    const double dlon = lon2 - lon1;

    const double s1 = std::sin(dlat / 2.0);
    const double s2 = std::sin(dlon / 2.0);

    const double h = s1 * s1 + std::cos(lat1) * std::cos(lat2) * s2 * s2;
    const double c = 2.0 * std::asin(std::min(1.0, std::sqrt(h)));

    return kEarthRadiusNm * c;
}

static double BearingDeg(const EuroScopePlugIn::CPosition& from, const EuroScopePlugIn::CPosition& to)
{
    const double lat1 = Deg2Rad(from.m_Latitude);
    const double lat2 = Deg2Rad(to.m_Latitude);
    const double dlon = Deg2Rad(to.m_Longitude - from.m_Longitude);

    const double y = std::sin(dlon) * std::cos(lat2);
    const double x = std::cos(lat1) * std::sin(lat2) - std::sin(lat1) * std::cos(lat2) * std::cos(dlon);

    double brng = Rad2Deg(std::atan2(y, x));
    brng = std::fmod((brng + 360.0), 360.0);
    return brng;
}

struct RunwayEnd
{
    std::string airport;
    std::string name;   // e.g. "27L"
    int heading = -1;   // deg, as provided by EuroScope sector element
    EuroScopePlugIn::CPosition thr; // threshold position
};

struct TrafficItem
{
    std::string callsign;
    std::string runway;
    double dist_nm = 0.0;     // direct distance to threshold
    double along_nm = 0.0;    // distance along extended centreline (approx)
    double xtrack_nm = 0.0;   // cross-track to extended centreline (approx)
    int alt_ft = 0;
    double score = 1e9;
};

struct DebugAircraft
{
    std::string callsign;
    bool fp_valid = false;
    std::string org;
    std::string dst;
    std::string ground;
    bool rt_valid = false;
    bool pos_valid = false;
    double lat = 0.0;
    double lon = 0.0;
    int alt_ft = 0;
    int track_deg = -1;
    int gs_kt = -1;
};

static bool IsLikelyIcao4(const std::string& s)
{
    if (s.size() != 4) return false;
    for (char c : s) {
        if (!(c >= 'A' && c <= 'Z')) return false;
    }
    return true;
}

static std::string ImpliedAirportFromPosition(const std::string& posCallsignUpper)
{
    // Typical EuroScope: "EGLL_TWR", "EGLL_APP", etc.
    const auto us = posCallsignUpper.find('_');
    if (us != std::string::npos) {
        const std::string maybe = posCallsignUpper.substr(0, us);
        if (IsLikelyIcao4(maybe)) return maybe;
    }
    // Fallback: first 4 chars if they look like ICAO
    if (posCallsignUpper.size() >= 4) {
        const std::string maybe = posCallsignUpper.substr(0, 4);
        if (IsLikelyIcao4(maybe)) return maybe;
    }
    return {};
}

// Minimal WinHTTP JSON POST to localhost
static bool PostJsonLocalhost(int port, const wchar_t* path, const std::string& jsonBody)
{
    HINTERNET hSession = WinHttpOpen(L"ESStats/1.0",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);

    if (!hSession) return false;

    // Important: set *session* timeouts too. Connect/resolve can otherwise block for longer than
    // the request timeouts, which is exactly how you end up freezing EuroScope.
    WinHttpSetTimeouts(hSession, 250, 250, 250, 250);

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

    WinHttpSetTimeouts(hRequest, 500, 500, 500, 500);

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

CESStatsPlugIn::~CESStatsPlugIn()
{
    m_httpStop.store(true);
    m_httpCv.notify_all();
    if (m_httpThread.joinable())
        m_httpThread.join();
}

CESStatsPlugIn::CESStatsPlugIn()
    : EuroScopePlugIn::CPlugIn(
        EuroScopePlugIn::COMPATIBILITY_CODE,
        "ESStats -> Mode-S Client (/api/euroscope)",
        "2.0.0",
        "ChatRadarController",
        "Posts assumed_now + handled_session into Mode-S Client over localhost")
{
    // Start background publisher thread so any localhost outages never block EuroScope.
    m_httpThread = std::thread([this]() { HttpWorker(); });
}

void CESStatsPlugIn::QueuePublish(std::string json)
{
    {
        std::lock_guard<std::mutex> lk(m_httpMutex);
        m_pendingJson = std::move(json);
        m_hasPending = true;
    }
    m_httpCv.notify_one();
}

void CESStatsPlugIn::HttpWorker()
{
    using namespace std::chrono;

    // Exponential backoff when Mode-S Client isn't running.
    milliseconds backoff{ 500 };
    constexpr milliseconds kBackoffMin{ 500 };
    constexpr milliseconds kBackoffMax{ 30'000 };
    steady_clock::time_point nextTry = steady_clock::now();

    for (;;)
    {
        std::unique_lock<std::mutex> lk(m_httpMutex);

        // Wait until we have something to send, or we're stopping.
        m_httpCv.wait(lk, [this]() { return m_httpStop.load() || m_hasPending; });
        if (m_httpStop.load())
            break;

        // Respect backoff window when the app is down.
        const auto now = steady_clock::now();
        if (now < nextTry)
        {
            m_httpCv.wait_until(lk, nextTry, [this]() { return m_httpStop.load(); });
            if (m_httpStop.load())
                break;
        }

        // Always send the most recent payload (we overwrite while pending).
        const std::string json = m_pendingJson;
        lk.unlock();

        const bool ok = PostJsonLocalhost(17845, L"/api/euroscope", json);

        lk.lock();
        if (ok)
        {
            m_hasPending = false;
            backoff = kBackoffMin;
            nextTry = steady_clock::now();
        }
        else
        {
            // Keep pending so we'll retry when Mode-S Client comes online.
            backoff = std::min(backoff * 2, kBackoffMax);
            nextTry = steady_clock::now() + backoff;
        }
    }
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
    m_assumedList.clear();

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
            if (!callsign.empty()) m_assumedList.push_back(callsign);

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

    // ---- Determine "my position" callsign (best-effort) --------------------
    std::string myPos;
    {
        // Primary: use EuroScope's "myself" controller callsign (works even if you haven't assumed anything yet).
        EuroScopePlugIn::CController me = ControllerMyself();
        const char* meCs = me.GetCallsign();
        if (meCs && *meCs)
            myPos = ToUpper(std::string(meCs));

        // Fallback: derive from an assumed aircraft's tracking controller callsign.
        if (myPos.empty())
        {
            EuroScopePlugIn::CFlightPlan fp = FlightPlanSelectFirst();
            while (fp.IsValid())
            {
                if (IsAssumedByMe(fp))
                {
                    const char* tcc = fp.GetTrackingControllerCallsign();
                    if (tcc && *tcc)
                    {
                        myPos = ToUpper(std::string(tcc));
                        break;
                    }
                }
                fp = FlightPlanSelectNext(fp);
            }
        }
    }

    const std::string airport = ImpliedAirportFromPosition(myPos);

    // ---- Load runway ends for the implied airport (from sector elements) ---
    std::vector<RunwayEnd> rwys;
    EuroScopePlugIn::CPosition airportPos{};
    bool haveAirportPos = false;
    int runwayElementsTotal = 0;
    int runwayElementsMatched = 0;
    std::string activeLandingRwy;
    std::string activeDepRwy;
    if (!airport.empty())
    {
        // Try to obtain the airport reference position (ARP) from AIRPORT sector elements.
        airportPos = EuroScopePlugIn::CPosition{};
        haveAirportPos = false;
        {
            EuroScopePlugIn::CSectorElement apEl = SectorFileElementSelectFirst(EuroScopePlugIn::SECTOR_ELEMENT_AIRPORT);
            while (apEl.IsValid())
            {
                const char* n = apEl.GetName();
                const std::string apu = ToUpper(n ? std::string(n) : std::string());
                if (apu == airport)
                {
                    if (apEl.GetPosition(&airportPos, 0))
                        haveAirportPos = true;
                    break;
                }
                apEl = SectorFileElementSelectNext(apEl, EuroScopePlugIn::SECTOR_ELEMENT_AIRPORT);
            }
        }

        auto tryLoadFromElementType = [&](int elementType)
        {
            EuroScopePlugIn::CSectorElement el = SectorFileElementSelectFirst(elementType);
            while (el.IsValid())
            {
                if (elementType == EuroScopePlugIn::SECTOR_ELEMENT_RUNWAY) ++runwayElementsTotal;
                // For AIRPORT elements, GetName() is typically the ICAO.
                // For RUNWAY elements, GetAirportName() may be populated depending on sector file format.
                std::string apu;
                if (elementType == EuroScopePlugIn::SECTOR_ELEMENT_AIRPORT)
                {
                    const char* n = el.GetName();
                    apu = ToUpper(n ? std::string(n) : std::string());
                }
                else
                {
                    // Runway elements: airport association is not consistent across sector formats.
                    // We'll try:
                    //   1) GetAirportName()
                    //   2) If empty or non-matching, also inspect GetName()
                    //   3) If still unknown, associate by proximity to the airport ARP (if we have it)
                    const char* ap = el.GetAirportName();
                    std::string apFromAirportName = ToUpper(ap ? std::string(ap) : std::string());

                    const char* nm = el.GetName();
                    std::string apFromName = ToUpper(nm ? std::string(nm) : std::string());

                    auto matchesAirport = [&](const std::string& s) -> bool {
                        if (s.empty()) return false;
                        if (s == airport) return true;
                        // Some files use "EGXC Coningsby" or just the airport name; accept substring match on ICAO.
                        if (s.find(airport) != std::string::npos) return true;
                        return false;
                    };

                    if (matchesAirport(apFromAirportName)) apu = airport;
                    else if (matchesAirport(apFromName)) apu = airport;
                    else apu.clear();

                    // Some sector file formats do not populate runway endpoint coordinates through CSectorElement::GetPosition,
                    // but if they do, we can also associate by proximity to the airport ARP.
                    if (apu.empty() && haveAirportPos && elementType == EuroScopePlugIn::SECTOR_ELEMENT_RUNWAY)
                    {
                        EuroScopePlugIn::CPosition p0{};
                        EuroScopePlugIn::CPosition p1{};
                        const bool has0 = el.GetPosition(&p0, 0);
                        const bool has1 = el.GetPosition(&p1, 1);
                        if ((has0 && HaversineNm(p0, airportPos) < 15.0) || (has1 && HaversineNm(p1, airportPos) < 15.0))
                            apu = airport;
                    }
                }

                if (apu == airport)
                {
                    if (elementType == EuroScopePlugIn::SECTOR_ELEMENT_RUNWAY) ++runwayElementsMatched;
                    for (int idx = 0; idx <= 1; ++idx)
                    {
                        EuroScopePlugIn::CPosition p{};
                        if (!el.GetPosition(&p, idx))
                            continue;

                        const char* rn = el.GetRunwayName(idx);
                        const std::string rnu = ToUpper(rn ? std::string(rn) : std::string());
                        const int hdg = el.GetRunwayHeading(idx);

                        if (!rnu.empty() && hdg >= 0)
                        {
                            // If runway activity dialog is used, EuroScope marks runways active for Arrival/Departure.
                            // Capture first active runway per category for this airport.
                            if (elementType == EuroScopePlugIn::SECTOR_ELEMENT_RUNWAY)
                            {
                                if (activeLandingRwy.empty() && el.IsElementActive(false, idx)) activeLandingRwy = rnu;
                                if (activeDepRwy.empty() && el.IsElementActive(true, idx)) activeDepRwy = rnu;
                            }

                            RunwayEnd re{};
                            re.airport = airport;
                            re.name = rnu;
                            re.heading = hdg;
                            re.thr = p;
                            rwys.push_back(re);
                        }
                    }
                }

                el = SectorFileElementSelectNext(el, elementType);
            }
        };

        // Prefer AIRPORT elements (common in sector files), fallback to RUNWAY elements.
        tryLoadFromElementType(EuroScopePlugIn::SECTOR_ELEMENT_AIRPORT);
        if (rwys.empty())
            tryLoadFromElementType(EuroScopePlugIn::SECTOR_ELEMENT_RUNWAY);
    }

    auto scoreArrival = [&](const RunwayEnd& rwy, const EuroScopePlugIn::CPosition& acPos, int altFt) -> TrafficItem
    {
        TrafficItem t{};
        t.runway = rwy.name;
        t.alt_ft = altFt;

        const double dist = HaversineNm(rwy.thr, acPos);
        const double brg_thr_to_ac = BearingDeg(rwy.thr, acPos);

        // On final, aircraft is *behind* the threshold on the approach side:
        // bearing from threshold to aircraft should be ~ (runway heading + 180).
        const double approach_from = std::fmod((double)rwy.heading + 180.0, 360.0);
        const double diff = std::abs(AngleDiffDeg(brg_thr_to_ac, approach_from));
        const double diffRad = Deg2Rad(diff);

        const double along = std::cos(diffRad) * dist;
        const double xtrk = std::abs(std::sin(diffRad) * dist);

        t.dist_nm = dist;
        t.along_nm = along;
        t.xtrack_nm = xtrk;

        // Reject: way off alignment or clearly "past" the threshold.
        if (diff > 75.0 || along < -1.0)
        {
            t.score = 1e9;
            return t;
        }

        // Altitude-weighted proximity (your example: 15nm @ 3000ft beats 9nm @ 20000ft)
        const double alt_k = 0.50; // nm penalty per 1000ft
        const double alt_pen = alt_k * (std::max(0, altFt) / 1000.0);

        // Alignment penalty: encourage properly established / near-centreline aircraft.
        const double xtrk_pen = 2.0 * xtrk;                 // 2nm score per 1nm off-centreline
        const double hdg_pen = std::max(0.0, diff - 15.0) * 0.25; // mild after 15deg

        // Use along-track when positive; if slightly "in front" (vectoring), still count but less.
        const double along_term = (along >= 0.0) ? along : (dist + 5.0);

        t.score = along_term + alt_pen + xtrk_pen + hdg_pen;
        return t;
    };

    auto scoreDeparture = [&](const RunwayEnd& rwy, const EuroScopePlugIn::CPosition& acPos, int altFt) -> TrafficItem
    {
        TrafficItem t{};
        t.runway = rwy.name;
        t.alt_ft = altFt;

        const double dist = HaversineNm(rwy.thr, acPos);

        // If we don't have a reliable ground position and we treat the aircraft as at the threshold,
        // dist will be ~0. In that case, report distance=0 and avoid bearing/heading penalties.
        if (dist < 1e-6)
        {
            t.dist_nm = 0.0;
            t.along_nm = 0.0;
            t.xtrack_nm = 0.0;
            t.score = 0.0;
            return t;
        }

        const double brg_thr_to_ac = BearingDeg(rwy.thr, acPos);

        // For departures, aircraft should be *ahead* of the threshold in the runway heading direction.
        const double diff = std::abs(AngleDiffDeg(brg_thr_to_ac, (double)rwy.heading));
        const double diffRad = Deg2Rad(diff);

        const double along = std::cos(diffRad) * dist;
        const double xtrk = std::abs(std::sin(diffRad) * dist);

        t.dist_nm = dist;
        t.along_nm = along;
        t.xtrack_nm = xtrk;

        if (diff > 90.0)
        {
            t.score = 1e9;
            return t;
        }

        const double alt_k = 0.25; // lighter for departures
        const double alt_pen = alt_k * (std::max(0, altFt) / 1000.0);
        const double xtrk_pen = 1.5 * xtrk;
        const double hdg_pen = std::max(0.0, diff - 20.0) * 0.15;

        t.score = dist + alt_pen + xtrk_pen + hdg_pen;
        return t;
    };

    // ---- Build candidate sets --------------------------------------------
    std::vector<TrafficItem> inbound;
    std::vector<TrafficItem> depa;
    std::vector<DebugAircraft> dbg;
    dbg.reserve(10);

    if (!airport.empty() && !rwys.empty())
    {
        EuroScopePlugIn::CFlightPlan fp = FlightPlanSelectFirst();
        while (fp.IsValid())
        {
            auto fpd = fp.GetFlightPlanData();
            const char* cs = fp.GetCallsign();
            const std::string callsign = ToUpper(cs ? std::string(cs) : std::string());

            const std::string org = ToUpper(fpd.GetOrigin() ? std::string(fpd.GetOrigin()) : std::string());
            const std::string dst = ToUpper(fpd.GetDestination() ? std::string(fpd.GetDestination()) : std::string());
            const char* gs0 = fp.GetGroundState();
            const std::string gsu = ToUpper(gs0 ? std::string(gs0) : std::string());

            // Lightweight debug snapshot (first 10 only)
            if (dbg.size() < 10)
            {
                DebugAircraft d{};
                d.callsign = callsign;
                d.fp_valid = fpd.IsReceived();
                d.org = ToUpper(fpd.GetOrigin() ? std::string(fpd.GetOrigin()) : std::string());
                d.dst = ToUpper(fpd.GetDestination() ? std::string(fpd.GetDestination()) : std::string());
                d.ground = ToUpper(fp.GetGroundState() ? std::string(fp.GetGroundState()) : std::string());

                EuroScopePlugIn::CRadarTarget drt = fp.GetCorrelatedRadarTarget();
                d.rt_valid = drt.IsValid();
                if (d.rt_valid)
                {
                    auto dpos = drt.GetPosition();
                    d.pos_valid = dpos.IsValid();
                    if (d.pos_valid)
                    {
                        auto p = dpos.GetPosition();
                        d.lat = p.m_Latitude;
                        d.lon = p.m_Longitude;
                        d.alt_ft = dpos.GetPressureAltitude();
                        d.track_deg = dpos.GetReportedHeadingTrueNorth();
                        d.gs_kt = dpos.GetReportedGS();
                    }
                }

                dbg.push_back(d);
            }

            EuroScopePlugIn::CRadarTarget rt = fp.GetCorrelatedRadarTarget();
            bool havePos = false;
            bool haveRtPos = false;
            EuroScopePlugIn::CPosition pos;
            int altFt = 0;
            if (rt.IsValid()) {
                auto posData = rt.GetPosition();
                if (posData.IsValid()) {
                    pos = posData.GetPosition();
                    havePos = PosLooksValid(pos);
                    haveRtPos = havePos;
                    altFt = posData.GetPressureAltitude();
                }
            }

            // NOTE: We intentionally do NOT fall back to airport ARP for missing positions here.
            // For arrivals we require a correlated radar position (haveRtPos).
            // For departures (DEPA), if we have no ground position we will treat the aircraft as at the
            // active departure runway threshold (distance 0) to avoid misleading ARP-based distances.

            if (!callsign.empty()) {
                // Inbound to airport (requires a correlated radar position)
                if (haveRtPos && !dst.empty() && dst == airport)
                {
                    // If the user has selected an active landing runway, only score against that end.
                    TrafficItem best{};
                    best.callsign = callsign;
                    bool scored = false;
                    for (const auto& r : rwys)
                    {
                        if (!activeLandingRwy.empty() && !RunwayNameMatches(r.name, activeLandingRwy))
                            continue;
                        auto t = scoreArrival(r, pos, altFt);
                        if (!scored || t.score < best.score) {
                            best = t;
                            best.callsign = callsign;
                            scored = true;
                        }
                    }
                    if (scored && best.score < 1e8) inbound.push_back(best);
                }

                // Departure ground-state: typically "DEPA" (do NOT use assumed list).
                // Some setups provide other variants; we treat any state starting with "DEP" as a departure.
                const bool isDepa = (gsu == "DEPA" || gsu == "DEP" || (gsu.size() >= 3 && gsu.rfind("DEP", 0) == 0));
                if (isDepa && (org.empty() || org == airport))
                {
                    // If the user has selected an active departure runway, ONLY score against that end.
                    // This avoids mistakenly picking the reciprocal end (e.g. 05L instead of 23R) when
                    // ground targets have no precise correlated radar position.
                    TrafficItem best{};
                    best.callsign = callsign;
                    bool scored = false;
                    for (const auto& r : rwys)
                    {
                        if (!activeDepRwy.empty() && !RunwayNameMatches(r.name, activeDepRwy))
                            continue;
                        const EuroScopePlugIn::CPosition depPos = (haveRtPos ? pos : r.thr);
                        auto t = scoreDeparture(r, depPos, altFt);
                        if (!scored || t.score < best.score) {
                            best = t;
                            best.callsign = callsign;
                            scored = true;
                        }
                    }
                    if (scored && best.score < 1e8) depa.push_back(best);
                }
            }

            fp = FlightPlanSelectNext(fp);
        }
    }

    // ---- Choose landing runway-in-use (best inbound established) ----------
    std::string landingRwy;
    if (!activeLandingRwy.empty())
    {
        landingRwy = activeLandingRwy;
    }
    else if (!inbound.empty())
    {
        // pick the runway that has the lowest "best aircraft score"
        double bestBest = 1e9;
        for (const auto& r : rwys)
        {
            double bestForR = 1e9;
            for (const auto& t : inbound)
                if (t.runway == r.name)
                    bestForR = std::min(bestForR, t.score);
            if (bestForR < bestBest) { bestBest = bestForR; landingRwy = r.name; }
        }
    }

    // ---- Choose departure runway-in-use (based on DEPA aircraft) ----------
    std::string depRwy;
    if (!activeDepRwy.empty())
    {
        depRwy = activeDepRwy;
    }
    else if (!depa.empty())
    {
        double bestBest = 1e9;
        for (const auto& r : rwys)
        {
            double bestForR = 1e9;
            for (const auto& t : depa)
                if (t.runway == r.name)
                    bestForR = std::min(bestForR, t.score);
            if (bestForR < bestBest) { bestBest = bestForR; depRwy = r.name; }
        }
    }

    // ---- Next arrival / departure ----------------------------------------
    TrafficItem nextArr{};
    nextArr.score = 1e9;
    if (!landingRwy.empty())
    {
        for (const auto& t : inbound)
            if (t.runway == landingRwy && t.score < nextArr.score)
                nextArr = t;
    }
    else
    {
        for (const auto& t : inbound)
            if (t.score < nextArr.score)
                nextArr = t;
    }

    TrafficItem nextDep{};
    nextDep.score = 1e9;
    if (!depRwy.empty())
    {
        for (const auto& t : depa)
            if (t.runway == depRwy && t.score < nextDep.score)
                nextDep = t;
    }
    else
    {
        for (const auto& t : depa)
            if (t.score < nextDep.score)
                nextDep = t;
    }

    // ---- JSON payload -----------------------------------------------------
    std::ostringstream ss;
    ss << "{"
       << "\"position\":\"" << JsonEscape(myPos) << "\","
       << "\"airport\":\"" << JsonEscape(airport) << "\","
       << "\"landing_runway\":\"" << JsonEscape(landingRwy) << "\","
       << "\"departure_runway\":\"" << JsonEscape(depRwy) << "\","
       << "\"runway_end_count\":" << rwys.size() << ","
       << "\"runway_elements_total\":" << runwayElementsTotal << ","
       << "\"runway_elements_matched\":" << runwayElementsMatched << ","
       << "\"have_airport_pos\":" << (haveAirportPos ? "true" : "false") << ","
       << "\"active_landing_runway\":\"" << JsonEscape(activeLandingRwy) << "\"," 
       << "\"active_departure_runway\":\"" << JsonEscape(activeDepRwy) << "\","
       << "\"assumed_now\":" << m_assumedNow << ","
       << "\"handled_session\":" << m_handledSession << ","
       << "\"assumed_list\":[";
    for (size_t i = 0; i < m_assumedList.size(); ++i)
    {
        if (i) ss << ",";
        ss << "\"" << JsonEscape(m_assumedList[i]) << "\"";
    }
    ss << "],";

    auto emitItem = [&](const char* key, const TrafficItem& t)
    {
        ss << "\"" << key << "\":";
        if (t.score >= 1e8 || t.callsign.empty())
        {
            ss << "null";
            return;
        }
        ss << "{"
           << "\"callsign\":\"" << JsonEscape(t.callsign) << "\","
           << "\"runway\":\"" << JsonEscape(t.runway) << "\","
           << "\"dist_nm\":" << t.dist_nm << ","
           << "\"along_nm\":" << t.along_nm << ","
           << "\"xtrack_nm\":" << t.xtrack_nm << ","
           << "\"alt_ft\":" << t.alt_ft << ","
           << "\"score\":" << t.score
           << "}";
    };

    emitItem("next_arrival", nextArr);
    ss << ",";
    emitItem("next_departure", nextDep);
    ss << ",";

    auto emitArray = [&](const char* key, const std::vector<TrafficItem>& items)
    {
        ss << "\"" << key << "\":[";
        bool first = true;
        for (const auto& t : items)
        {
            if (t.score >= 1e8 || t.callsign.empty()) continue;
            if (!first) ss << ",";
            first = false;
            ss << "{"
               << "\"callsign\":\"" << JsonEscape(t.callsign) << "\","
               << "\"runway\":\"" << JsonEscape(t.runway) << "\","
               << "\"dist_nm\":" << t.dist_nm << ","
               << "\"along_nm\":" << t.along_nm << ","
               << "\"xtrack_nm\":" << t.xtrack_nm << ","
               << "\"alt_ft\":" << t.alt_ft << ","
               << "\"score\":" << t.score
               << "}";
        }
        ss << "]";
    };

    emitArray("inbound", inbound);
    ss << ",";
    emitArray("depa", depa);

    // Debug block (safe: first 10 aircraft only)
    ss << ",\"debug_aircraft\":[";
    for (size_t i = 0; i < dbg.size(); ++i)
    {
        if (i) ss << ",";
        const auto& d = dbg[i];
        ss << "{";
        ss << "\"callsign\":\"" << JsonEscape(d.callsign) << "\",";
        ss << "\"fp_received\":" << (d.fp_valid ? "true" : "false") << ",";
        ss << "\"org\":\"" << JsonEscape(d.org) << "\",";
        ss << "\"dst\":\"" << JsonEscape(d.dst) << "\",";
        ss << "\"ground\":\"" << JsonEscape(d.ground) << "\",";
        ss << "\"rt_valid\":" << (d.rt_valid ? "true" : "false") << ",";
        ss << "\"pos_valid\":" << (d.pos_valid ? "true" : "false") << ",";
        ss << "\"lat\":" << d.lat << ",";
        ss << "\"lon\":" << d.lon << ",";
        ss << "\"alt_ft\":" << d.alt_ft << ",";
        ss << "\"track_deg\":" << d.track_deg << ",";
        ss << "\"gs_kt\":" << d.gs_kt;
        ss << "}";
    }
    ss << "]";

    ss << ",\"ts_ms\":" << ts_ms << "}";

    // Hand off to background thread so EuroScope never blocks when Mode-S Client isn't running.
    QueuePublish(ss.str());
}
