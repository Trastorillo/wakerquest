// The dynamic resolution in the headset (xr.ini dynres, the options menu's Realidad virtual >
// "Resolución dinámica"; Android only, off by default): the internal resolution of the mode in effect
// (xr.ini's resolution / stereo_resolution / window_resolution, the window's fewer lines as it grows)
// goes down one step when the game's frame rate stays low and up one when it holds, through the same
// path as a mode change (pc_menu.cpp syncVrResolution -> setVrScale -> VISetFrameBufferScale).
//
// - The rate: the lower of the game's frames (over the wall time between pc_menu.cpp's frames, one per
//   game frame) and the frames the headset showed (wq_xr_frames_shown: Aurora's frames the XR layer
//   copied once its GPU had finished them), over windows of 1 s. Not the compositor's 72/90 Hz: it
//   reprojects whatever the game hands it. 1.1.1: the game's own rate alone stayed at 30 under a
//   GPU-bound scene (the game thread records ahead; the GPU finished a frame in three, the rest
//   replaced before shown), so dynres went back up while the headset showed 10 fps. The shown rate
//   with a tolerance (10% and a frame: the window's edge, the 60 fps mode's beat against 72 Hz); going
//   up also needs the headset to show 80% of the game's frames. A window with nothing shown (the
//   headset not rendering) is not counted.
// - Down one step (a tenth of the mode's lines) after dynres_down_s windows in a row (1) under
//   dynres_low_fps (27), two steps when the window's rate is under dynres_drop2_fps (20); up one after
//   dynres_up_s windows in a row (10) at dynres_high_fps (29.5) or more. Between the two, nothing. 2.2:
//   3 windows before, and two steps under 60% of dynres_low_fps (16.2): the window sat at 19-22 fps for
//   long. Always the window's average over 1 s, never a frame alone; a window with a hitch in it (a
//   frame over kHitchNs, 100 ms: a pipeline built, a short load) is not low when the game kept its rate
//   without those frames, and takes one step at most.
// - A step up that drops again within 20 s doubles the next wait to go up (10, 20, 40... 120 s); 60 s
//   at a level without a step down resets it. At 30 fps the game paces itself, so its rate cannot
//   show headroom: going up is a probe, and this keeps it from flipping every few seconds.
// - A step down that did not raise the rate by 1 fps while the GPU was not busy (under 90%, or no
//   reading: the CPU is the limit, many characters, Windfall) holds further steps down for 30 s: lower
//   lines would not help. With the GPU at its limit it goes on down to dynres_min.
// - Never under dynres_min (0.7) of the mode's lines, nor over them: xr.ini's resolutions are the top.
//   2.4.1: when dynres_min of them is more than dynres_floor_lines (756), it goes on down past it, a tenth
//   at a time as before, to dynres_floor_lines (the last step to those lines exactly): the floor is the
//   lower of the two. 1620 lines: 1134, 972, 810, 756 (1134 before); 1512: ... 907, 756; 1404: ... 842,
//   756; 1080 (0.7 = 756) and 918 (643) as before. The thermal cap's steps are not floored so.
// - 2.2: beside the vegetation's adaptive distance (pc_veg_distance.cpp), in every mode: up to 2.1.1 a
//   step down waited until it was at vegetation_min, which took seconds of plants going while the game
//   showed 19-22 fps; fewer plants help only where there are plants, fewer lines everywhere the GPU is
//   the limit (and the no-gain hold above keeps a CPU-bound scene from losing lines for nothing). Both
//   come back up on their own.
// - Each step resizes the EFB (Aurora recreates its render targets and clears the copy caches: a
//   hitch of a frame or two), so the 2 s after a step, frames over 250 ms (loading, a pipeline built),
//   the options menu, the headset's panel and a session not shown are not counted.
// - A change of the mode's key or of its value (the mode, the 3D, the Resolución row, a preset) starts
//   over at the top. settings.ini's Resolución interna (COS_FB_SCALE) in effect at the start: idle
//   until the headset's resolution is applied once (the caller's `idle`).
//
// 2.2: the thermal cap (xr.ini thermal_dynres, on by default, with dynres on or off): the same steps of
// the mode's lines, from the headset's heat instead of the frame rate. The lower of the two caps is drawn
// (the higher of the two levels).
// - The reading, on a thread of its own every kThermalPollNs (5 s; the headroom answers NaN when asked
//   more than about once a second, and its binder call stays off the game's thread): AThermal's headroom
//   forecast for 10 s ahead (API 31; 1.0 = severe throttling) and its current status (API 30). A NaN
//   headroom (the first calls, or a device without the forecast) leaves the status alone. Without
//   AThermal's manager (the thermal service missing: PowerManager's Java API asks the same service, so it
//   is no fallback), the SoC's thermal zone or the battery's temperature from sysfs, when readable.
// - Hot: the headroom at thermal_headroom_high (0.85) or over, or the status MODERATE or worse: down one
//   step at once, then another every kThermalDownNs (20 s) while hot, never under thermal_min (0.6).
// - Cool: the headroom under thermal_headroom_low (0.7) and the status under MODERATE (with no headroom,
//   the status NONE): after kThermalUpNs (60 s) cool in a row, up one step; another 60 s for the next.
//   Between the two thresholds the level holds (and the cool time starts over).
// - "[vr] thermal:" in the log at each step (headroom, status, temperature, lines from and to) and every
//   kThermalLogNs (30 s) while on.
#include "pc/pc_vr.h"
#include "pc_internal.h"

#include <algorithm>
#include <cmath>
#include <unistd.h>

#if defined(__ANDROID__)
#include "wq_xr.h"

#include <android/thermal.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#endif

#if defined(__ANDROID__)
extern "C" int pc_fps60_test(void); // pc_frame.cpp: the 60 fps mode is on

namespace {

// 2.4.1: down to 0.2 for dynres_floor_lines (dynresFloor); dynres_min and thermal_min stop at 0.5
constexpr float kFactors[] = {1.0f, 0.9f, 0.8f, 0.7f, 0.6f, 0.5f, 0.4f, 0.3f, 0.2f};
constexpr int kLevels = (int)(sizeof(kFactors) / sizeof(kFactors[0]));
constexpr uint64_t kSecondNs = 1000000000ull;
constexpr uint64_t kLongFrameNs = 250000000ull;  // a frame this long is a load or a hitch: not counted
constexpr uint64_t kHitchNs = 100000000ull;  // a frame this long in a window: one step down at most
constexpr unsigned kUpWindows = 10;      // the wait to go up before xr.ini's dynres_up_s is read
constexpr unsigned kUpWindowsMax = 120;
constexpr uint64_t kSettleNs = 2 * kSecondNs;         // after a step: the resize's hitch
// 2.5: after a stage is created (a load, even of the stage already there: pc::gStageSerial), and after the session
// gets the focus back (the system's menu, the headset taken off): its pipelines, textures and the headset's buffers
// made anew keep the headset from showing frames for a few seconds while the game runs at 30 and the GPU is half
// idle (2.5's test: "6.7 fps, shown 5.1, GPU 49%" right after the sea's load, 1728 -> 1382 lines for nothing; and
// "12.0 fps, shown 10.0" with the session no longer focused, just before quitting)
constexpr uint64_t kStageSettleNs = 6 * kSecondNs;
// 2.5: a second under the low rate with the game itself at it or over and the GPU under this: the headset did not
// show the frames for another reason (a load's aftermath, pipelines built); fewer lines would not help
constexpr float kNotGpuBusy = 70.0f;
constexpr uint64_t kUnstableNs = 20 * kSecondNs;      // a step down this soon after a step up
constexpr uint64_t kStableNs = 60 * kSecondNs;        // a level held this long: the wait back to 10 s
constexpr uint64_t kNoGainHoldNs = 30 * kSecondNs;    // no gain from a step down: no more for this long

struct State {
    bool on = false;
    int level = 0;
    int key = 0;          // the mode's base lines when the level was set (a change starts over)
    uint64_t lastNs = 0;  // the previous frame (0: none counted)
    uint64_t winNs = 0;
    unsigned winFrames = 0;
    bool winHitch = false;        // a frame over kHitchNs in the window, and the time and frames of those
    uint64_t winHitchNs = 0;
    unsigned winHitchFrames = 0;
    uint64_t winStartNs = 0;      // the window's wall start, and the headset's frames shown then
    uint32_t winShownStart = 0;
    unsigned low = 0, high = 0;  // windows in a row under / over the thresholds
    unsigned upWait = kUpWindows;
    uint64_t changeNs = 0;       // the last step
    uint64_t upNs = 0;           // the last step up
    uint64_t holdDownUntil = 0;  // no step down before this (no gain)
    float fpsBeforeDown = 0.0f;  // the rate that made the last step down (0: checked)
    float lastFps = 0.0f;
} s;

void resetCount() {
    s.lastNs = 0;
    s.winNs = 0;
    s.winFrames = 0;
    s.winStartNs = 0;
    s.winHitch = false;
    s.winHitchNs = 0;
    s.winHitchFrames = 0;
    s.low = s.high = 0;
}

int linesAt(int lines, int level) {
    if (level == 0) return lines;  // the mode's own, as without dynres
    // even lines, never under 360 (COS_FB_SCALE 0.75)
    const int v = (int)std::lround(lines * kFactors[level] / 2.0f) * 2;
    return v < 360 ? 360 : v;
}

// The lowest level a fraction of the mode's lines allows (dynres_min, thermal_min)
int floorLevelOf(float minFraction) {
    int level = 0;
    while (level + 1 < kLevels && kFactors[level + 1] >= minFraction - 0.001f) level++;
    return level;
}

// 2.4.1: the dynamic resolution's floor for `lines`: its lowest level, and in *floorLines the lines that
// level is drawn with (0: as linesAt, as before). dynres_min's level when its lines are at
// dynres_floor_lines or under (nothing changes from 2.4); else the steps go on past it to the first one at
// dynres_floor_lines or under, drawn at dynres_floor_lines.
int dynresFloor(const WqXrTable& table, int lines, int* floorLines) {
    const int minLevel = floorLevelOf(table.dynresMin);
    const int floor = (std::max(table.dynresFloorLines, 360) / 2) * 2;  // even lines, as linesAt's
    *floorLines = 0;
    if (lines <= 0 || linesAt(lines, minLevel) <= floor) return minLevel;
    int level = minLevel;
    while (level + 1 < kLevels && linesAt(lines, level) > floor) level++;
    if (linesAt(lines, level) <= floor) *floorLines = floor;
    return level;
}

// The dynamic resolution's lines at `level` (the floor's past dynres_min's level)
int dynresLinesAt(int lines, int level, int floorLines) {
    return level == 0 ? lines : std::max(linesAt(lines, level), floorLines);
}

// The lines drawn: the lower of the two caps, the dynamic resolution's and the thermal one's
int drawnLines(int lines, int level, int therm, int floorLines) {
    return std::min(dynresLinesAt(lines, level, floorLines), linesAt(lines, therm));
}

// ---- The thermal cap -----------------------------------------------------------------------------

constexpr uint64_t kThermalPollNs = 5 * kSecondNs;   // the headroom: about once a second at most
constexpr uint64_t kThermalDownNs = 20 * kSecondNs;  // still hot: the next step down after this
constexpr uint64_t kThermalUpNs = 60 * kSecondNs;    // cool this long in a row: a step up
constexpr uint64_t kThermalLogNs = 30 * kSecondNs;   // the periodic line
constexpr int kThermalForecastS = 10;
// with only a temperature (no AThermal): the SoC's and the battery's, hot and cool (degrees C)
constexpr float kSocHot = 58.0f, kSocCool = 52.0f;
constexpr float kBatteryHot = 42.0f, kBatteryCool = 39.0f;

// Set by the game's thread (pc_vr_dynres_lines), read by the thermal thread
std::atomic_bool s_thermalOn{false};
std::atomic<float> s_thermalHigh{0.85f}, s_thermalLow{0.7f};
std::atomic_int s_thermalFloor{4};
std::atomic_int s_thermalLines{0};  // the mode's lines, for the log
// Set by the thermal thread: the level it asks for (0: none)
std::atomic_int s_thermalLevel{0};

const char* statusName(int status) {
    switch (status) {
    case ATHERMAL_STATUS_NONE: return "none";
    case ATHERMAL_STATUS_LIGHT: return "light";
    case ATHERMAL_STATUS_MODERATE: return "moderate";
    case ATHERMAL_STATUS_SEVERE: return "severe";
    case ATHERMAL_STATUS_CRITICAL: return "critical";
    case ATHERMAL_STATUS_EMERGENCY: return "emergency";
    case ATHERMAL_STATUS_SHUTDOWN: return "shutdown";
    default: return "unknown";
    }
}

// A sysfs file's first number, or NaN
float readNumber(const char* path) {
    FILE* f = fopen(path, "r");
    if (f == nullptr) return NAN;
    double v = NAN;
    if (fscanf(f, "%lf", &v) != 1) v = NAN;
    fclose(f);
    return (float)v;
}

// The temperature in degrees C: the SoC's thermal zone (its type "soc", else one with "soc" in it), else
// the battery's (its zone, else power_supply's tenths of a degree); NaN when none is readable (the app's
// SELinux domain may not read them). *soc: which.
struct TempSource {
    char path[96] = {};
    float divisor = 1.0f;
    bool soc = false;
    bool searched = false;
};

void findTempSource(TempSource& t) {
    t.searched = true;
    int socExact = -1, socLike = -1, battery = -1;
    for (int i = 0; i < 128; i++) {
        char path[96], type[64] = {};
        snprintf(path, sizeof path, "/sys/class/thermal/thermal_zone%d/type", i);
        FILE* f = fopen(path, "r");
        if (f == nullptr) continue;
        if (fgets(type, sizeof type, f) == nullptr) type[0] = '\0';
        fclose(f);
        type[strcspn(type, "\r\n")] = '\0';
        if (!strcmp(type, "soc") && socExact < 0) socExact = i;
        else if (strstr(type, "soc") != nullptr && socLike < 0) socLike = i;
        else if (strstr(type, "battery") != nullptr && battery < 0) battery = i;
    }
    const int zone = socExact >= 0 ? socExact : socLike >= 0 ? socLike : battery;
    if (zone >= 0) {
        snprintf(t.path, sizeof t.path, "/sys/class/thermal/thermal_zone%d/temp", zone);
        t.soc = zone != battery;
        t.divisor = 1000.0f;  // millidegrees (a small value is taken as degrees, below)
        if (std::isfinite(readNumber(t.path))) return;
    }
    snprintf(t.path, sizeof t.path, "/sys/class/power_supply/battery/temp");
    t.soc = false;
    t.divisor = 10.0f;
    if (!std::isfinite(readNumber(t.path))) t.path[0] = '\0';
}

float readTemp(TempSource& t) {
    if (!t.searched) findTempSource(t);
    if (t.path[0] == '\0') return NAN;
    const float v = readNumber(t.path);
    if (!std::isfinite(v)) return NAN;
    // some thermal zones give degrees as they are (a millidegree value under 200 is not real);
    // power_supply's tenths always divided (190 is 19 C, not 190)
    return t.divisor != 1000.0f || std::fabs(v) >= 200.0f ? v / t.divisor : v;
}

void thermalThread() {
    AThermalManager* manager = AThermal_acquireManager();
    TempSource temp;
    int level = 0;
    uint64_t stepNs = 0, coolSince = 0, logNs = 0;
    bool loggedSource = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(kThermalPollNs));
        if (!s_thermalOn.load()) {
            if (level != 0) {
                pc::writef(STDERR_FILENO, "[vr] thermal: off; the cap lifted\n");
            }
            level = 0;
            s_thermalLevel.store(0);
            coolSince = 0;
            stepNs = 0;
            continue;
        }
        const uint64_t now = pc::monotonicNs();
        float headroom = NAN;
        int status = ATHERMAL_STATUS_ERROR;
        if (manager != nullptr) {
            headroom = AThermal_getThermalHeadroom(manager, kThermalForecastS);
            status = AThermal_getCurrentThermalStatus(manager);
        }
        const float celsius = readTemp(temp);
        if (!loggedSource) {
            loggedSource = true;
            pc::writef(STDERR_FILENO, "[vr] thermal: on (%s; temperature %s%s; down at headroom %.2f or status "
                       "moderate, up after 60 s under %.2f, down to %.2f of the lines)\n",
                       manager != nullptr ? "AThermal headroom and status" : "no AThermal manager: temperature only",
                       temp.path[0] != '\0' ? (temp.soc ? "SoC " : "battery ") : "unreadable",
                       temp.path[0] != '\0' ? temp.path : "", s_thermalHigh.load(), s_thermalLow.load(),
                       kFactors[s_thermalFloor.load()]);
        }
        const bool hasHeadroom = std::isfinite(headroom);
        const bool hasStatus = status >= ATHERMAL_STATUS_NONE;
        const float high = s_thermalHigh.load(), low = s_thermalLow.load();
        bool hot = false, cool = false;
        if (hasHeadroom || hasStatus) {
            hot = (hasHeadroom && headroom >= high) || (hasStatus && status >= ATHERMAL_STATUS_MODERATE);
            cool = !hot && (!hasStatus || status < ATHERMAL_STATUS_MODERATE) &&
                   (hasHeadroom ? headroom < low : status == ATHERMAL_STATUS_NONE);
        } else if (std::isfinite(celsius)) {
            hot = celsius >= (temp.soc ? kSocHot : kBatteryHot);
            cool = celsius < (temp.soc ? kSocCool : kBatteryCool);
        }
        const int floor = s_thermalFloor.load();
        const int lines = s_thermalLines.load();
        char tempText[24] = "";
        if (std::isfinite(celsius)) snprintf(tempText, sizeof tempText, ", %.1f C", celsius);
        int next = level > floor ? floor : level;
        const char* why = nullptr;
        if (hot) {
            coolSince = 0;
            if (next < floor && (next == 0 || now - stepNs >= kThermalDownNs)) {
                next++;
                why = "hot";
            }
        } else if (cool) {
            if (coolSince == 0) coolSince = now;
            if (next > 0 && now - coolSince >= kThermalUpNs) {
                next--;
                coolSince = now;  // another minute for the next step
                why = "cool";
            }
        } else {
            coolSince = 0;  // between the thresholds: the level holds
        }
        if (next != level) {
            pc::writef(STDERR_FILENO, "[vr] thermal: %s (headroom %.2f, status %s%s): %d -> %d lines (%.2f of %d)\n",
                       why != nullptr ? why : "thermal_min raised", headroom, statusName(status), tempText,
                       linesAt(lines, level), linesAt(lines, next), kFactors[next], lines);
            level = next;
            stepNs = now;
            s_thermalLevel.store(level);
            logNs = now;
        } else if (now - logNs >= kThermalLogNs) {
            pc::writef(STDERR_FILENO, "[vr] thermal: headroom %.2f, status %s%s; cap %.2f (%d lines of %d)\n",
                       headroom, statusName(status), tempText, kFactors[level], linesAt(lines, level), lines);
            logNs = now;
        }
    }
}

// The thermal cap's level for the game's thread: starts the thread at the first call, passes it the
// settings and the mode's lines
int thermalLevel(const WqXrTable& table, int lines) {
    static bool started = false;
    s_thermalOn.store(table.thermalDynres);
    s_thermalHigh.store(table.thermalHeadroomHigh);
    s_thermalLow.store(table.thermalHeadroomLow);
    s_thermalFloor.store(floorLevelOf(table.thermalMin));
    s_thermalLines.store(lines);
    if (!table.thermalDynres) return 0;
    if (!started) {
        started = true;
        std::thread(thermalThread).detach();
    }
    return std::min(s_thermalLevel.load(), s_thermalFloor.load());
}

// The dynamic resolution's level (0 when off), with the thermal cap's level `therm` in effect
int dynresLevel(const WqXrTable& table, int lines, int base, bool idle, int therm, int floorLevel, int floorLines) {
    const unsigned downWindows = (unsigned)std::max(1L, std::lround(table.dynresDownS));
    const unsigned upWindows = (unsigned)std::max(1L, std::lround(table.dynresUpS));
    if (table.dynres != s.on) {
        s.on = table.dynres;
        pc::writef(STDERR_FILENO, "[vr] dynres: %s (the frames the headset shows: down under %.1f fps for %u s, "
                   "two steps under %.1f, up at %.1f for %u s, down to %.2f of the lines or %d, the lower)\n",
                   s.on ? "on" : "off", table.dynresLowFps, downWindows, table.dynresDrop2Fps,
                   table.dynresHighFps, upWindows, table.dynresMin, table.dynresFloorLines);
        s.level = 0;
        s.upWait = upWindows;
        resetCount();
    }
    if (!s.on || lines <= 0) {
        return 0;
    }
    if (base != s.key) {
        // the mode, the 3D, the row or a preset: its own resolution again, from the top
        if (s.level != 0 && s.key != 0) {
            pc::writef(STDERR_FILENO, "[vr] dynres: the mode's resolution changed (%d): back to the top\n", base);
        }
        s.key = base;
        s.level = 0;
        s.upWait = upWindows;
        s.fpsBeforeDown = 0.0f;
        resetCount();
    }
    // floorLevel (dynresFloor): the lowest level dynres_min and dynres_floor_lines allow
    if (s.level > floorLevel) s.level = floorLevel;  // dynres_min or dynres_floor_lines raised meanwhile

    WqXrHead head;
    if (idle || !wq_xr_head(&head)) {
        resetCount();
        return s.level;
    }
    const uint64_t now = pc::monotonicNs();
    // 2.5: a stage created or the focus lost (kStageSettleNs): nothing counted while unfocused and for a while after
    // either, the counts in a row from zero
    {
        static unsigned stageSerial = 0;
        static uint64_t settleFromNs = 0;
        if (pc::gStageSerial != stageSerial || !wq_xr_focused()) {
            stageSerial = pc::gStageSerial;
            settleFromNs = now;
        }
        if (settleFromNs != 0 && now - settleFromNs < kStageSettleNs) {
            resetCount();  // (the counts in a row too)
            return s.level;
        }
    }
    const uint64_t dt = s.lastNs != 0 ? now - s.lastNs : 0;
    s.lastNs = now;
    if (dt == 0 || now - s.changeNs < kSettleNs) {
        return s.level;
    }
    if (dt > kLongFrameNs) {
        // a load or a hitch: the window starts over (the counts in a row stay)
        s.winNs = 0;
        s.winFrames = 0;
        s.winStartNs = 0;
        s.winHitch = false;
        s.winHitchNs = 0;
        s.winHitchFrames = 0;
        return s.level;
    }
    if (dt > kHitchNs) {
        s.winHitch = true;
        s.winHitchNs += dt;
        s.winHitchFrames++;
    }
    if (s.winStartNs == 0) {
        s.winStartNs = now;
        s.winShownStart = wq_xr_frames_shown();
    }
    s.winNs += dt;
    s.winFrames++;
    if (s.winNs < kSecondNs) {
        return s.level;
    }
    const float gameFps = (float)(s.winFrames * 1e9 / (double)s.winNs);
    const uint32_t shownNow = wq_xr_frames_shown();
    const bool noneShown = shownNow == s.winShownStart;
    const float shownFps = now > s.winStartNs ? (float)((shownNow - s.winShownStart) * 1e9 / (double)(now - s.winStartNs))
                                              : gameFps;
    const bool hitch = s.winHitch;
    // the game's rate without the hitches: at the low threshold or over, the hitch alone made the second low
    const float steadyFps = hitch && s.winNs > s.winHitchNs + kSecondNs / 4
                                ? (float)((s.winFrames - s.winHitchFrames) * 1e9 / (double)(s.winNs - s.winHitchNs))
                                : 0.0f;
    s.winNs = 0;
    s.winFrames = 0;
    s.winStartNs = 0;
    s.winHitch = false;
    s.winHitchNs = 0;
    s.winHitchFrames = 0;
    if (noneShown) {
        // nothing shown for a second while the game runs: the headset is not rendering (taken off, the
        // system's menu over it), not a slow GPU; the window is not counted
        s.low = s.high = 0;
        return s.level;
    }
    // The shown rate with a tolerance: a frame of the window's edge, and a tenth for the 60 fps mode's
    // beat against the headset's 72 Hz (a frame now and then replaced before the layer takes it). A
    // GPU-bound scene shows a third to a half of the game's frames, far under it either way.
    const float shownTol = shownFps * 1.1f + 1.0f;
    // down on the lower of the two; up on the game's rate, with the headset showing most of its frames
    const float fps = std::min(gameFps, shownTol);
    const bool showsMost = shownFps >= 0.8f * gameFps;
    s.lastFps = fps;
    const float busy = wq_xr_gpu_busy();  // percent, -1 unknown
    const float scale = pc_fps60_test() != 0 ? 2.0f : 1.0f;
    const float lowFps = table.dynresLowFps * scale, highFps = table.dynresHighFps * scale;
    const float drop2Fps = table.dynresDrop2Fps * scale;
    // dynres_up_s changed meanwhile: the wait from it (a longer one after a failed step up stays)
    if (s.upWait < upWindows) s.upWait = upWindows;

    // the first window after a step down: did it help?
    if (s.fpsBeforeDown > 0.0f) {
        if (fps < s.fpsBeforeDown + 1.0f && fps < lowFps && busy < 90.0f) {
            s.holdDownUntil = now + kNoGainHoldNs;
            pc::writef(STDERR_FILENO, "[vr] dynres: %.1f fps after the step down (%.1f before), GPU %.0f%%: not the "
                       "GPU; no further step down for 30 s\n", fps, s.fpsBeforeDown, busy);
        }
        s.fpsBeforeDown = 0.0f;
    }
    if (fps < lowFps && hitch && steadyFps >= lowFps) {
        s.low = s.high = 0;  // a hitch (a pipeline built, a short load) in an otherwise steady second
    } else if (fps < lowFps && gameFps >= lowFps && busy >= 0.0f && busy < kNotGpuBusy) {
        s.low = s.high = 0;  // 2.5: the game at its rate, the GPU half idle: not the GPU (kNotGpuBusy)
    } else if (fps < lowFps) {
        s.high = 0;
        s.low++;
    } else if (fps >= highFps && showsMost) {
        s.low = 0;
        s.high++;
    } else {
        s.low = s.high = 0;
    }
    if (s.level > 0 && s.upWait > upWindows && now - s.changeNs >= kStableNs) {
        s.upWait = upWindows;  // a level held a minute: the wait to go up back to dynres_up_s
    }

    int next = s.level;
    const char* why = nullptr;
    if (s.low >= downWindows && std::max(s.level, therm) < floorLevel && now >= s.holdDownUntil) {
        // far under (a GPU-bound scene at 10-20 fps): two steps at once, unless a hitch was in the window.
        // From the level drawn (the thermal cap's when lower): a step under it, or nothing would change
        const bool two = fps < drop2Fps && !hitch;
        next = std::min(floorLevel, std::max(s.level, therm) + (two ? 2 : 1));
        why = two ? "far under" : hitch ? "low, a hitch in the second" : "low";
        if (s.upNs != 0 && now - s.upNs < kUnstableNs) {
            s.upWait = s.upWait * 2 > kUpWindowsMax ? kUpWindowsMax : s.upWait * 2;
        }
        s.fpsBeforeDown = fps;
    } else if (s.high >= s.upWait && s.level > 0) {
        next = s.level - 1;
        why = "steady";
        s.upNs = now;
    }
    if (next != s.level) {
        const int to = drawnLines(lines, next, therm, floorLines);
        pc::writef(STDERR_FILENO, "[vr] dynres: %.1f fps (%s; game %.1f, shown %.1f, GPU %.0f%%): %d -> %d lines "
                   "(%.2f of %d)%s%s\n", fps, why, gameFps, shownFps, busy,
                   drawnLines(lines, s.level, therm, floorLines), to, (float)to / (float)lines, lines,
                   next == floorLevel && next > s.level ? (floorLines > 0 ? "; the floor (dynres_floor_lines)"
                                                                          : "; the floor (dynres_min)")
                                                        : "",
                   next < s.level ? "" : s.upWait > upWindows ? "; next step up after a longer wait" : "");
        s.level = next;
        s.changeNs = now;
        s.low = s.high = 0;
        s.lastNs = 0;
    }
    return s.level;
}

} // namespace
#endif

int pc_vr_dynres_lines(int lines, int base, bool idle) {
#if defined(__ANDROID__)
    WqXrTable table;
    wq_xr_table(&table);
    // the lower of the two caps: the frame rate's (dynres) and the heat's (thermal_dynres)
    // idle (a menu, the headset's panel, settings.ini's Resolución interna in effect): the thermal cap as
    // last applied, as the dynamic resolution's level (a step now would replace settings.ini's lines with
    // xr.ini's, maybe more of them)
    static int thermHeld = 0;
    const int thermNow = lines > 0 ? thermalLevel(table, lines) : 0;
    if (!idle || !table.thermalDynres) thermHeld = thermNow;
    const int therm = thermHeld;
    int floorLines = 0;
    const int floorLevel = dynresFloor(table, lines, &floorLines);
    const int level = dynresLevel(table, lines, base, idle, therm, floorLevel, floorLines);
    if (lines <= 0) return lines;
    // 2.4.1: by lines, not levels: the dynamic resolution's last step may be drawn at dynres_floor_lines
    const int out = drawnLines(lines, level, therm, floorLines);
    static int drawnFrom = 0, drawn = 0;
    if (lines == drawnFrom && out != drawn) {
        // any step resizes the EFB (the thermal cap's too): its hitch is not counted
        s.changeNs = pc::monotonicNs();
        s.lastNs = 0;
    }
    drawnFrom = lines;
    drawn = out;
    return out;
#else
    (void)base;
    (void)idle;
    return lines;
#endif
}
