// WakerQuest's headset layer: the game on a giant screen in the Meta Quest (OpenXR), and the Touch
// controllers as a GameCube controller.
//
// Modelled on Sunshine Quest's gx_xr.cpp and pad.cpp (the Khronos loader started with
// xrInitializeLoaderKHR, XR_KHR_android_create_instance and XR_KHR_opengl_es_enable, an sRGB
// swapchain for the screen, the same Touch bindings). The difference is the renderer: Aurora draws
// with Dawn on Vulkan on its own threads, so this layer runs apart from it, on a thread of its own
// with its own EGL context, at the headset's rate:
//   - Aurora's present pass draws each frame into one of its three AHardwareBuffers (Aurora patch
//     0023, include/aurora/xr.h) and publishes it with a sync file. Each XR frame takes the newest,
//     waits for that fence on the GPU (EGL_ANDROID_native_fence_sync), samples the buffer through an
//     EGLImage and copies it to the screen's swapchain; when the copy has run it hands the buffer
//     back (aurora_xr_present_done).
//   - The screen is a quad layer in the LOCAL space, at the picture's aspect (16:9 in widescreen, Aurora
//     patch 0032), where xr.ini puts it, over the room (XR_FB_passthrough) when the headset has it, in a
//     frame (screen_frame, the window's too).
//   - The controllers drive an SDL virtual gamepad, which Aurora sees as any other controller: left
//     stick = control stick, right stick = C-stick, A/B/X/Y as labelled, triggers = L and R (analog),
//     the right stick's click = Z, the left controller's menu button = START. Aurora's rumble reaches
//     both hands. The rest is the headset's own (fase 2), in every mode:
//       - the left stick's click (L3): the GC's D-pad up (the dungeon map, the sea chart).
//       - the left grip + Y: the settings panel (wq_panel.cpp) opened or closed; with the game's options
//         menu open, that menu closed. Never the game's.
//       - the grips: what they are on (the giant screen, the window, the model, the screen's ambience with
//         ambient_move, the HUD's or the dialogues' panel, the settings panel while open): one moves it and
//         turns it, both also size it; the right stick's click while holding puts it back (updateGrips).
//       - a grip held and the right stick: the world's scale (the model's span, the window's scale, the
//         screen's ambience, or the screen's width with no ambience); the stick is not the game's meanwhile.
//     Whatever a grip or the stick changes is saved to xr.ini when the grips are let go.
// Settings: <files>/user/xr.ini (distance, width, height, passthrough, refresh), read again when it
// changes (checked every second). Every step goes to switchwaker.log as "[xr] ...".
#include "wq_xr.h"
#include "wq_panel.h"
#include "ui_canvas.h"
#include "wq_sky.h"
#include "wq_reproj.h"

#include <aurora/xr.h>

extern "C" __attribute__((noreturn)) void pc_exit(int code);  // native/include/pc/pc_harness.h
extern "C" void COSAISetPaused(bool paused);                  // native/sdk/include/cos_sdk/audio.h

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h> // after gl3.h, which defines its types
#include <SDL3/SDL.h>
#include <android/hardware_buffer.h>
#include <jni.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <algorithm>
#include <vector>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

namespace {

void xrlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void xrlog(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[xr] %s\n", line);
    fflush(stderr);
}

// (1.1.4: a value that is not a number, a NaN or an infinity read from xr.ini, gives lo)
float clampf(float v, float lo, float hi) { return !std::isfinite(v) ? lo : v < lo ? lo : v > hi ? hi : v; }

// ---- Settings (<files>/user/xr.ini) --------------------------------------------------------------

// The window's size against its cost (windowLines, only with window_res_by_size = 1; 2.2: off by
// default, the window at window_resolution whatever its size, lowered only by dynres): its eyes are the EFB (lines times the head's aspect)
// stretched over the window's fitted frustum, and a wider window shows more of the world, so above
// kWindowRefWidth the internal resolution falls as ref / width, in steps of kWindowStep lines (0.05 of
// the scale), never below kWindowMinLines (0.60); kWindowMaxWidth is where that floor is reached from
// the default 864 lines (0.80): 1.6 * 0.80 / 0.60 = 2.13 m.
constexpr float kWindowRefWidth = 1.6f;
constexpr float kWindowMaxWidth = 2.2f;
constexpr float kWindowLiftMax = 1.0f;  // window_lift: the game camera raised or lowered at most this (m)
constexpr float kScreenCamMax = 5.0f;   // screen_cam_depth: the game camera moved at most this (m of the game)
constexpr uint64_t kDpadLeastNs = 100000000ull;  // a D-pad press lasts at least this, for the game to see it
constexpr int kWindowMinLines = 648;
constexpr int kWindowStep = 54;
// 2.4.1: the window's resolution never over 1296 lines (1.20): at 1620 the GPU stayed at 99% with the
// dynamic resolution at its floor (1134 lines) and 5-12 fps; at 1080 it holds 756-864. window_resolution
// over it (and resolution's, for a file without the key) is drawn at this, and 0 (the headset's own, 2208
// lines) too; not the immersive mode's
constexpr int kWindowResolutionMax = 1296;

// The defaults (fase 2): the values Trasto plays with (his xr.ini of 1.0.8-fase1; of 2-11-2026 since 1.1.4:
// the window mode), the places included but the bubble's turn and the ambience's place. 2.2: his resolutions
// and each mode's sizes, distances, heights and scales of 30-11-2026; not where a grip put things to the
// side or turned them, nor the game cameras he moved or raised (screen_cam_depth, window_lift, immersive_*);
// the file a fresh install writes (kDefaultSettings) holds the same. The resolutions' -1 stays (older files).
struct Settings {
    float distance = 1.074f; // m in front of where the player looked at the start
    float width = 0.85f;     // m; the height follows the picture (16:9 widescreen, 4:3 without)
    float screenScale = 0.94f;  // 1.1.8: the game's world on the giant screen, as the window's scale (more: smaller, deeper)
    float screenCamDepth = 0.0f;  // 1.1.9: the game camera moved along its view on the giant screen (m of the game; more: closer)
    float height = -0.103f;  // m above eye height
    float screenX = -0.015f; // m to the right (a grip moves it, as the window's)
    float screenYaw = 7.3f;  // degrees, turned to the left (a grip turns it)
    bool screenFrame = true; // the wooden frame around it (drawn here, procedurally)
    bool passthrough = true; // the room around the screen instead of black
    // the Rendimiento preset last chosen (kPresetKeys): 0 personal (the values by hand), 1 ahorro,
    // 2 equilibrado, 3 maximo. Only a label: the values are the other keys', applied when it is chosen
    // (wq_xr_set), never at start; a file without it (older ones) is personal.
    int perfPreset = 0;
    // Hz, the headset's nearest at or below; 72 runs cooler (90 shows 30 fps evenly). One per mode (1.1.9,
    // activeRefresh): refresh for the flat giant screen, stereo_refresh for it in 3D, window_refresh,
    // diorama_refresh. -1 (a file without the key, older ones): refresh's. 1.5: the flat giant screen at 90
    // by default (at 72 its 30 fps came in uneven steps, 3 and 2 frames: the picture jerked as the camera
    // turned); a file's refresh stays as it is
    int refresh = 90;
    int stereoRefresh = -1, windowRefresh = -1, dioramaRefresh = -1;
    bool cpuLow = false;     // the CPU at its sustained low level (Ahorro); else the CPU is left as it is
    // stereoscopic 3D (Aurora patch 0024): each eye its own picture of the scene
    // twice the drawing (stereo_resolution has fewer lines for it). mode = pantalla: on is Pantalla 3D, off
    // Pantalla (1.1.9: the settings show them as one mode; xr.ini keeps both keys, as older files have them)
    bool stereo = true;
    float stereoStrength = 0.108f;  // how far the distance moves per eye, in half picture widths
    float stereoFocus = 100.0f;     // the depth (game units) that stays on the screen; nearer comes out of it
    float bowStereoStrength = 0.009f;  // 1.2.1: the depth while aiming the bow, as it is (no width nor scale in it)
    float hudWidth = 0.9f;          // the diorama's HUD panel, metres across (behind the model)
    // the game's internal height in pixels in the headset (COS_FB_SCALE = lines / 480), one per mode
    // (activeResolution): resolution for the flat giant screen, diorama_resolution for the bubble,
    // stereo_resolution for the giant screen in 3D, window_resolution for the window. Applied at start and again when the mode or
    // the 3D changes (pc_menu.cpp syncVrResolution); 0 = the headset window's own (4128x2208, too much).
    // -1 (a file without the key, older ones): resolution's. A fresh install's file has each (2.2: 1404, 972,
    // 864 and 918: the flat screen the sharpest).
    int resolution = 1404;        // 1.30 of 1080 lines (the menu's scale); 1.1.9: the flat screen holds more than 972
    int stereoResolution = -1;    // the 3D draws every frame twice: 972 (0.90) in a new file
    int windowResolution = -1;    // the window draws a wider view per eye: 864 (0.80) in a new file; 2.4.1: at most
                                  // kWindowResolutionMax (1296, 1.20; 0 too)
    int dioramaResolution = -1;   // the bubble's own (resolution's while the file has none; 1728 in a new file, 2.5)
    // 2.2: the window at window_resolution whatever its width (only the dynamic resolution lowers it); 1 =
    // fewer lines past kWindowRefWidth (windowLines), as up to 2.1.1: the player saw two resolutions only,
    // and a lower one as the window grew
    bool windowResBySize = false;
    // the diorama (mode = maqueta, pc_vr_diorama.cpp): the world as a model in the room, in a bubble
    // (a sphere, as GalaxyQuest's) or on a table (a box)
    bool diorama = false;                        // the default mode: ventana (1.1.4; maqueta before)
    bool sphere = true;
    float tableWidth = 0.77f, tableDepth = 0.7f;  // m: the bubble's diameter, or the table's width and depth
    float tableSpan = 70.5f;                     // m of the game's world across it (more: more to draw)
    float tableDistance = 0.379f;                // m, its middle in front of the eyes
    float tableHeight = 0.224f;                  // m, Link (the table's top) below the eyes
    float tableFade = 0.05f;                     // m, the edges' fade
    bool tableFollowYaw = true;                  // the world turns with the game camera
    bool viewRelative = true;                    // the left stick relative to the player's view of the model
    bool autoScreen = true;                      // first-person views on the giant screen
    bool windowHudOn = true;                     // the window: the HUD and dialogues over it (else on panels)
    // the window's HUD moved, turned and sized by a grip on it (1.1.4): window_hud_pose (x, y, z in metres
    // in the window's own space, from where the window puts it; yaw in degrees) and window_hud_scale
    float windowHudPose[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float windowHudScale = 1.0f;
    bool windowHudMove = false;  // window_hud_move (1.1.5): the grips hold the window's HUD, not the window
    bool cineScreen = true;                      // 1.1.8 (key cine_only): cutscenes only on the giant screen in 3D
    // the title screen on the giant screen, flat, whatever the mode: always (1.1.1; an old intro_2d key in
    // xr.ini is ignored)
    bool intro2d = true;
    // the talk zoom (pc_vr_diorama.cpp): during cutscenes and dialogues the bubble closes in on who
    // talks (talk_zoom of its span) and the game's 2D (the dialogue box) shows on a panel beside it
    bool talkZoomOn = true;
    float talkZoom = 0.7f;
    bool talkScreen = true;
    // see Link through what stands in front of him (Aurora patch 0031): a hole this many of the game's
    // metres around him
    bool seeThroughOn = false;
    float seeThroughRadius = 0.8f;
    bool birdsFree = true;                       // the flying birds around the room, outside the bubble
    float birdRange = 2.5f;                      // how far, in the bubble's radii
    // the room's ambience (mode = pantalla, pc_vr_ambient.cpp): the game's own seagulls, crabs, small
    // birds, wind lines and rain drawn again outside the giant screen, fading with the distance from it
    bool ambient = true;        // on since 1.0.5 (tried live)
    float ambientRange = 3.0f;  // m from the screen's edge where it has faded out
    bool ambientTestLink = false;  // the test's actor: Link instead of the nearest seagull
    bool ambientMask = true;       // hidden where the screen is (0: drawn over it too, for the tests)
    // the giant screen's ambience moved and sized by hand (ambient_move: the grips hold it instead of
    // the screen): metres in the room, degrees about the vertical through the screen's middle, a scale
    bool ambientMove = true;
    // 2.56: GitHub looked at once when the game starts; a newer version: the update card on the frame
    bool updateAtStart = true;
    // the open roof (wq_sky.cpp, 1.2.3): the ceiling opens, the walls come down, the sky and the sea around
    bool ambientFlowers = false;  // the flowers on the game's screen, fixed in the room (1.2.6)
    // the immersive mode (mode = inmersivo, 1.4): `window` is true with it, without the window's mask
    bool immersive = false;
    float immersiveLink = 0.30f;   // m, Link's height: how large the world is around the player
    float immersiveDepth = 0.0f;   // m, the camera moved forward (grip izquierdo + stick izquierdo)
    float immersiveLift = 0.0f;    // m, the camera raised (grip derecho + stick izquierdo)
    int immersiveResolution = 1728;  // lines (2.5, with eye_aspect; 1512 in 2.2, 1080 before)
    // 2.5: in the immersive mode and the model (the head's frustum) each eye's picture as wide as that frustum
    // (wq_xr_eye_aspect), not as the window's shape (1.87:1, which drew ~1.6 times the pixels across that the
    // eye sees): fewer pixels at the same lines. eye_aspect 0: as before
    bool eyeAspect = true;
    // 2.5 (gpu_gate): the game waits (at most gpu_gate_ms) before a new frame while the headset still waits for the
    // GPU to finish one it took: no frame drawn only to be replaced before shown (wq_xr_gpu_gate). 0: as before
    bool gpuGate = false;  // (off: the game's speed is its frame rate, so it cannot wait long enough to help)
    float gpuGateMs = 12.0f;
    bool roofOpen = false;
    float roofWall = 1.0f;    // m above the floor, the walls once down
    float roofRadius = 2.5f;  // m around the room's middle, where they stand
    bool ambientWorld = true;  // anchored in the room (the world's, around Link); false: the game camera's view
    float ambientX = 0.236f, ambientY = 0.394f, ambientZ = -0.244f, ambientYaw = -26.3f, ambientScale = 0.81f;
    float tableX = 0.096f;                       // m, to the right of straight ahead (the grip moves it)
    float tableYaw = -19.0f;                     // degrees, the world turned by the grip (-180..180)
    float dialogueBack = 0.3f;                   // m, the dialogue panel behind the model's middle
    // the HUD's panel, fixed in the room (m in the LOCAL space, and its yaw in degrees): moved only by
    // a grip on it, not with the model
    float hudPose[4] = {-0.147f, 0.152f, -0.512f, 15.0f};
    // m, the dialogues' panel moved by hand (a grip on it) from its place above the model; it moves with it
    float dialogueOffset[3] = {0, 0, 0};
    // m, the settings panel from the eyes when it opens (right, up, and ahead negative, in the head's
    // heading); a grip moves it (wq_panel.cpp)
    float panelOffset[3] = {0.034f, 0.160f, -1.622f};
    // the settings panel's (language = es, en or fr): 0 Spanish, 1 English, 2 French. English by default
    // (1.5; Spanish before): a file's language = es, written by an older version or chosen, stays
    int language = 1;
    // the window (mode = ventana, pc_vr_diorama.cpp): the world at its own scale through a rectangle in
    // the room (16:9), the game camera's eye window_depth in front of it looking through it (what it sees
    // nearer than that comes out, up to window_popout); each eye looks through it from
    // where it is, and what is near comes out of it toward the player (window_popout)
    bool window = true;  // the default mode (1.1.4)
    float windowWidth = 0.48f;    // m across, up to kWindowMaxWidth
    float windowDistance = 0.641f;  // m, its middle in front of the eyes
    float windowHeight = -0.171f; // m above eye height
    float windowX = -0.218f;      // m to the right (a grip moves it)
    float windowYaw = 16.7f;      // degrees, turned to the left (a grip turns it)
    float windowScale = 20.0f;    // the game's metres per metre of the room (more: the world smaller)
    float windowLift = 0.078f;    // the game camera raised in the window (m of the room; grips + left stick)
    float windowDepth = 0.1f;     // m, the game camera's eye in front of the window (caps the pop-out)
    bool windowPopoutOn = true;   // near things come out of the window (off: cut at its plane)
    float windowPopout = 1.3f;     // m, how far
    float windowDrawDistance = 200.0f;  // the game's metres at scale 1 (more with window_scale): the sea's
                                        // horizon; farther actors and models are not drawn
    float npcDrawDistance = 20.0f;  // the game's metres from Link: the characters (NPC_*) farther are not
                                    // drawn, every mode (pc_npc_distance.cpp); 0 = no limit
    // the vegetation's adaptive draw distance (pc_veg_distance.cpp, on by default): the palms, grass,
    // bushes, trees and flowers all drawn while the game keeps its 30 fps; when the frame rate falls
    // (frames lost) the farthest go first, step by step down to vegetation_min metres from Link,
    // shrinking away at the edge, and come back the same way when the load falls
    bool vegAdaptive = true;
    float vegMin = 20.0f;   // the game's metres
    float vegMax = 120.0f;  // the distance with no load (all drawn within the game's own culling)
    float palmDrawDistance = 30.0f;  // the palms (Obj_Lpalm) always within this many of the game's metres
                                     // from Link, fading at the edge (the game draws them 2.4 times its far
                                     // plane); 0 = as the game
    // the dynamic resolution (pc_vr_dynres.cpp, on by default): the mode's lines go down one step (a
    // tenth of them) when the game stays under dynres_low_fps for dynres_down_s (1 s; 2.2: 3 s before,
    // and only once the vegetation's adaptive distance was at vegetation_min), two at once under
    // dynres_drop2_fps (20), and up one when it holds dynres_high_fps for dynres_up_s (10 s; longer after
    // a step up that did not hold); never under dynres_min of them. 2.4.1: or under dynres_floor_lines when
    // dynres_min of the mode's lines is more than those (the floor is the lower of the two: 1620 lines go
    // down to 756, not 1134); never over the mode's lines
    bool dynres = true;
    float dynresLowFps = 27.0f;
    float dynresHighFps = 29.5f;
    float dynresMin = 0.7f;
    float dynresDownS = 1.0f;
    float dynresUpS = 10.0f;
    float dynresDrop2Fps = 20.0f;
    int dynresFloorLines = 756;  // 2.4.1 (480-1080)
    // 2.2: the thermal cap (pc_vr_dynres.cpp, on by default, with or without dynres): the headset's thermal
    // headroom (AThermal, a 10 s forecast; 1 = severe throttling) over thermal_headroom_high, or its thermal
    // status at moderate or worse, takes the mode's lines down a step (a tenth), another every 20 s while it
    // stays so, never under thermal_min of them; under thermal_headroom_low for 60 s, a step back up.
    // The lower of the two caps (dynres's, this) is the one drawn.
    bool thermalDynres = true;
    float thermalHeadroomHigh = 0.85f;
    float thermalHeadroomLow = 0.7f;
    float thermalMin = 0.6f;
    // the special scenes (pc_vr_diorama.cpp): some cutscenes (the Helmaroc King taking Aryll on Outset).
    // In the bubble, it closes in on the bird (special_zoom of its span); with special_window, through
    // the window in any mode instead, at the world's own size, the camera deep in front of it and much
    // coming out (never past the camera: the pop-out stops 2 cm short of window_depth_special)
    bool specialScenes = true;
    bool specialWindow = false;
    float specialZoom = 0.5f;
    float windowDepthSpecial = 2.0f;   // m
    float windowPopoutSpecial = 1.8f;  // m
    float windowFade = 0.03f;     // m, the pop-out front's fade (the sides end sharp at the frame: 1.0.8)
    bool windowVignette = false;  // a comfort vignette when the camera moves fast (not done yet)
    // rama reproyeccion: the window's, the model's and the immersive mode's eyes drawn again at every headset frame
    // for where the eyes are now, with Aurora's depth (wq_reproj.cpp). 0 off (as before), 1 on (the eyes' position
    // now), 2 on (the eyes' whole pose and frustum now)
    int reprojection = 1;
    // reprojection_refine: each pixel along its line of sight in the depth (wq_reproj.cpp); 0 off, 2 the pixels that
    // did not converge in magenta
    int reprojectionRefine = 0;
    // reprojection_edges: the depth edges as two layers, the near moved rigidly over the background (wq_reproj.cpp;
    // only with reprojection_refine 0); 0 the grid alone (as 2.0), 2 the edge cells tinted
    int reprojectionEdges = 1;
    // reprojection_grid: 1 the fine grid (a vertex every 3 texels of the eye's depth, on their centres), 0 the fixed
    // 160 x 90 one (as 2.1)
    int reprojectionGrid = 1;
    // reprojection_edge_mode (with reprojection_edges on): 0 the cut, the near and far layers (as 2.2); 1 the fine
    // edges, each edge pixel found along its line of sight in the depth (wq_reproj.cpp kFineFs). Its default is
    // WQR_EDGE_MODE_DEFAULT (wq_reproj.h), kDefaultSettings's too
    int reprojectionEdgeMode = WQR_EDGE_MODE_DEFAULT;
};

#define WQR_STRINGIFY_(x) #x
#define WQR_STRINGIFY(x) WQR_STRINGIFY_(x)
const char kDefaultSettings[] =
    "# WakerQuest: the screen in the headset. Read again while playing.\n"
    "# The controllers: left grip + Y opens and closes the settings panel (and closes the game's options\n"
    "# menu); the GC's D-pad: the left stick's click up (the dungeon map, the sea chart), left grip + X down,\n"
    "# right grip + B left, + A right (pressed as the grip closes: what it took stays where it was); a grip holds what it is on (the screen, the window, the model, the ambience, a panel):\n"
    "# one moves and turns it, both also size it; with a grip held, the right stick scales the world (the\n"
    "# model's bubble_span, the window's window_scale, the screen's ambience's ambient_scale, or the giant screen's\n"
    "# screen_scale (the world's size on it: its 3D depth) when the ray is on it or it has no ambience) and its click puts what is held back in its place; the right stick's click\n"
    "# alone is the game's Z. Saved here when let go.\n"
    "# distance and width in metres, height in metres above the eyes,\n"
    "# passthrough 1 = the room around the screen, the window and the bubble, 0 = black (open roof: a beach).\n"
    "distance = 1.074\n"
    "width = 0.85\n"
    "# screen_scale 1 = the screen's 3D as it is; more: the world smaller, deeper. The eyes' separation does not\n"
    "# grow with width (1.1.8): stereo_strength is for width 0.65 and shrinks as the screen grows.\n"
    "screen_scale = 0.94\n"
    "# screen_cam_depth = the game camera moved along its view on the giant screen, in metres of the game\n"
    "# (-5 to 5; more: closer; left grip + left stick). Off in cutscenes, dialogues and first person; forward\n"
    "# it stops short of Link.\n"
    "screen_cam_depth = 0\n"
    "height = -0.103\n"
    "# screen_x (m to the right) and screen_yaw (degrees): a grip moves and turns the screen, both\n"
    "# grips change its width (saved here); screen_frame 1 = a frame around it.\n"
    "screen_x = -0.015\n"
    "screen_yaw = 7.3\n"
    "screen_frame = 1\n"
    "passthrough = 1\n"
    "# language = es, en or fr: the settings panel's.\n"
    "language = en\n"
    "# perf_preset = ahorro, equilibrado, maximo or personal: the settings panel's Rendimiento, which sets\n"
    "# the refresh rates, cpu_low, the resolutions, bubble_span, window_draw_distance and\n"
    "# npc_draw_distance\n"
    "# when chosen (changing one of those by hand makes it personal); the values below always win at start.\n"
    "# cpu_low 1 = the CPU at its sustained low level.\n"
    "perf_preset = personal\n"
    "# the refresh rate per mode in Hz (72, 80, 90, 120), applied when the mode changes: refresh = the giant\n"
    "# screen, stereo_refresh = the giant screen in 3D, window_refresh = the window, diorama_refresh = the bubble.\n"
    "refresh = 90\n"
    "stereo_refresh = 72\n"
    "window_refresh = 72\n"
    "diorama_refresh = 72\n"
    "cpu_low = 0\n"
    "# 3D: stereo 1/0 (with mode = pantalla, Pantalla 3D or Pantalla); stereo_strength = depth of what is far (0.004-0.3; for width 0.65, the effective one is scaled by width),\n"
    "# stereo_focus = the distance in the game that stays on the screen (50-2500); in cutscenes and dialogues\n"
    "# everything stays behind the screen.\n"
    "stereo = 1\n"
    "stereo_strength = 0.108\n"
    "stereo_focus = 100\n"
    "# bow_stereo_strength = the depth while aiming the bow (0-0.3); a grip + the right stick while aiming sets it.\n"
    "bow_stereo_strength = 0.009\n"
    "# the game's internal height in pixels per mode (864, 918, 1080, 1404...), applied when the mode or\n"
    "# the 3D changes: resolution = the giant screen, diorama_resolution = the bubble (resolution's while\n"
    "# it is not here), stereo_resolution = the giant screen in 3D, window_resolution = the window (at most\n"
    "# 1296, 1.20: more, or 0, is drawn at 1296). The options menu's Resolucion sets the current mode's.\n"
    "resolution = 1404\n"
    "stereo_resolution = 972\n"
    "window_resolution = 864\n"
    "diorama_resolution = 1728\n"
    "# The window up to 2.2 m wide, always at window_resolution (only dynres and thermal_dynres lower it);\n"
    "# window_res_by_size 1 = past 1.6 m it draws with fewer lines (as 1.6 / width, down to 648).\n"
    "window_res_by_size = 0\n"
    "# mode = pantalla (a giant screen, in 3D with stereo = 1), maqueta (the world as a model in the room) or\n"
    "# ventana (a window).\n"
    "mode = ventana\n"
    "# the model: shape = esfera (a bubble, as in Galaxy) or caja (a table); bubble_size = its diameter\n"
    "# in m (the table's width), bubble_span = metres of the game across it, bubble_distance and\n"
    "# bubble_height (Link below the eyes) in m, bubble_x (m to the right) and bubble_yaw (degrees) where a\n"
    "# grip put it, bubble_fade = the edge's fade in m; table_depth (cm) for the box; table_follow_yaw 1 =\n"
    "# the world turns with the game camera. Also in the options menu.\n"
    "shape = esfera\n"
    "bubble_size = 0.77\n"
    "bubble_span = 70.5\n"
    "bubble_distance = 0.379\n"
    "bubble_height = 0.224\n"
    "bubble_x = 0.096\n"
    "bubble_yaw = -19.0\n"
    "bubble_fade = 0.05\n"
    "table_depth = 70\n"
    "table_follow_yaw = 1\n"
    "# the model's panels: hud_width (m) and hud_pose (x, y, z in m, yaw in degrees: where a grip put the HUD);\n"
    "# bird_range = how far the birds fly around the bubble, in its radii.\n"
    "hud_width = 0.9\n"
    "hud_pose = -0.147,0.152,-0.512,15.0\n"
    "bird_range = 2.5\n"
    "# panel_offset = the settings panel from the eyes when it opens (m: right, up, ahead negative).\n"
    "panel_offset = 0.034,0.160,-1.622\n"
    "# mode = ventana: the world at its own size through a window in the room. window_width (m, 16:9),\n"
    "# window_distance, window_height (above the eyes), window_x in m; window_yaw in degrees;\n"
    "# window_scale = metres of the game per metre (1 = real size); window_depth = the game camera in front\n"
    "# of the window (m); window_popout_on 1 = near things come out of it, up to window_popout m (and\n"
    "# never past the camera); window_draw_distance = the game's metres drawn (at scale 1), the horizon;\n"
    "# window_hud_on 1 = the HUD over the window (else on panels below and above it); window_lift = the\n"
    "# game camera raised in the window (m of the room, under 0 lowered; right grip held + the left stick).\n"
    "# The left grip alone + the left stick changes window_depth.\n"
    "window_width = 0.48\n"
    "window_distance = 0.641\n"
    "window_height = -0.171\n"
    "window_x = -0.218\n"
    "window_yaw = 16.7\n"
    "window_scale = 20\n"
    "window_lift = 0.078\n"
    "window_depth = 0.1\n"
    "window_popout_on = 1\n"
    "window_popout = 1.3\n"
    "window_draw_distance = 200\n"
    "window_hud_on = 1\n"
    "# the window's HUD where a grip on it put it: window_hud_pose (x, y, z in m in the window's space, yaw\n"
    "# in degrees) and window_hud_scale; grip + right stick click puts it back.\n"
    "window_hud_pose = 0,0,0,0\n"
    "window_hud_scale = 1\n"
    "# window_hud_move 1 = the grips hold the window's HUD (one moves and turns it, both size it) instead of\n"
    "# the window; else grip + trigger on the HUD takes it.\n"
    "window_hud_move = 0\n"
    "# npc_draw_distance = the game's metres from Link within which the characters are drawn, every mode\n"
    "# (the ones in a cutscene or a dialogue always); 0 = all.\n"
    "npc_draw_distance = 20\n"
    "# vegetation_adaptive 1 = the palms, grass, bushes and flowers all drawn while the game keeps 30 fps; when\n"
    "# the frame rate falls (frames lost), the farthest are left out step by step, never nearer than\n"
    "# vegetation_min m from Link, and come back when the load falls (vegetation_max: the top, in m).\n"
    "vegetation_adaptive = 1\n"
    "vegetation_min = 20\n"
    "vegetation_max = 120\n"
    "# palm_draw_distance = the game's metres from Link within which the palms are drawn, always (they shrink\n"
    "# away at the edge); 0 = as far as the game draws them.\n"
    "palm_draw_distance = 30\n"
    "# dynres 1 = the resolution follows the frame rate (with the vegetation's, not after it): one step down\n"
    "# (a tenth of the mode's lines) when the game stays under dynres_low_fps for dynres_down_s seconds (1-10;\n"
    "# averages of 1 s), two at once under dynres_drop2_fps, one up when it holds dynres_high_fps for\n"
    "# dynres_up_s seconds (3-60); never under dynres_min of the mode's resolution (0.5-1), or, when that is\n"
    "# more than dynres_floor_lines lines (480-1080), under those (1620 lines go down to 756). The fps are for\n"
    "# 30 fps (doubled with the 60 fps mode). The resolutions above stay the top.\n"
    "dynres = 1\n"
    "dynres_low_fps = 27\n"
    "dynres_high_fps = 29.5\n"
    "dynres_min = 0.7\n"
    "dynres_down_s = 1\n"
    "dynres_up_s = 10\n"
    "dynres_drop2_fps = 20\n"
    "dynres_floor_lines = 756\n"
    "# thermal_dynres 1 = the resolution follows the headset's heat too (with dynres on or off): one step down\n"
    "# when the thermal headroom (a 10 s forecast; 1 = severe throttling) goes over thermal_headroom_high or\n"
    "# the thermal status is moderate or worse, another every 20 s while it stays hot, never under thermal_min\n"
    "# of the mode's resolution (0.5-1); one step up after 60 s under thermal_headroom_low. With dynres, the\n"
    "# lower of the two is drawn.\n"
    "thermal_dynres = 1\n"
    "thermal_headroom_high = 0.85\n"
    "thermal_headroom_low = 0.7\n"
    "thermal_min = 0.6\n"
    "# cutscenes and dialogues in the bubble: talk_zoom_on 1 = it closes in on who talks (talk_zoom of\n"
    "# its span), talk_screen 1 = the game's 2D (the dialogue box) on a panel beside it. 1.1.8: cine_only 1 =\n"
    "# the real cutscenes (not the dialogues) show only the giant screen in 3D, with no model, window or\n"
    "# ambience, and back to the mode after them (a second later, so short chained ones do not flicker).\n"
    "talk_zoom_on = 1\n"
    "talk_zoom = 0.7\n"
    "talk_screen = 1\n"
    "cine_only = 1\n"
    "# seethrough_on 1 = Link seen through what stands in front of him, a hole seethrough_radius m around him.\n"
    "seethrough_on = 0\n"
    "seethrough_radius = 0.8\n"
    "# special_scenes 1 = some cutscenes (the Helmaroc King on Outset): the bubble closes in on the bird\n"
    "# (special_zoom of its span); special_window 1 = through the window in any mode instead, at real size,\n"
    "# the camera window_depth_special m in front of it, window_popout_special m coming out.\n"
    "special_scenes = 1\n"
    "special_zoom = 0.5\n"
    "special_window = 0\n"
    "window_depth_special = 2.0\n"
    "window_popout_special = 1.8\n"
    "# mode = pantalla: ambient 1 = the game's own seagulls, crabs, birds, wind lines and rain also\n"
    "# outside the screen, in the room, fading out ambient_range m from its edge.\n"
    "ambient = 1\n"
    "ambient_range = 3\n"
    "# mode = inmersivo: the world around the player, seen from the game's camera. immersive_link = Link's height\n"
    "# in m (0.3 to 1; grip + right stick), immersive_depth = the camera moved forward in m (left grip + left stick),\n"
    "# immersive_lift = raised in m (right grip + left stick), immersive_resolution = its lines.\n"
    "immersive_link = 0.30\n"
    "immersive_depth = 0\n"
    "immersive_lift = 0\n"
    "immersive_resolution = 1728\n"
    "# eye_aspect 1 = in the immersive mode and the model each eye drawn as wide as what it sees (fewer pixels at\n"
    "# the same lines); 0 = as wide as the window's shape, as before 2.5.\n"
    "eye_aspect = 1\n"
    "# gpu_gate 1 = the game waits for the GPU (up to gpu_gate_ms) when it falls behind, instead of drawing frames\n"
    "# that the headset would never show (less GPU work and heat when the GPU is at its limit); 0 = as before 2.5.\n"
    "gpu_gate = 0\n"
    "gpu_gate_ms = 12\n"
    "# ambient_flowers 1 = the flowers on the game's screen in the room, as its characters, each staying where it\n"
    "# first showed while it is on the screen.\n"
    "ambient_flowers = 0\n"
    "# roof_open 1 = the room's ceiling opens and its walls come down to roof_wall m, the sky and the sea of the\n"
    "# game over them. The walls are the headset's Space Setup; without one, a circle of roof_radius m.\n"
    "roof_open = 0\n"
    "roof_wall = 1.0\n"
    "roof_radius = 2.5\n"
    "# tests: ambient_test = seagull (the nearest to Link) or link; ambient_mask 0 = drawn over the screen too.\n"
    "ambient_test = seagull\n"
    "ambient_mask = 1\n"
    "# the ambience moved (metres, degrees) and sized from where the screen puts it; ambient_move 1 = the grips\n"
    "# hold it instead of the screen (both: its size; the right stick's click: back in its place).\n"
    "ambient_x = 0.236\n"
    "ambient_y = 0.394\n"
    "ambient_z = -0.244\n"
    "ambient_yaw = -26.3\n"
    "ambient_scale = 0.81\n"
    "ambient_move = 1\n"
    "# 2.56: look at GitHub when the game starts; a newer version shows a card on the frame (the laser and the\n"
    "# trigger on it: download and install)\n"
    "update_check_start = 1\n"
    "# ambient_anchor = world: anchored in the room around Link, not turning with the game camera; camera: as\n"
    "# the camera sees it (lined up with the screen's picture, moving with the camera).\n"
    "ambient_anchor = world\n"
    "# reprojection 1 = the window, the model and the immersive mode drawn again at every headset frame for where\n"
    "# the eyes are now, with the game's depth (near things no longer jump at 30 Hz as the head moves); 0 = off.\n"
    "reprojection = 1\n"
    "# reprojection_refine 1 = each pixel found along its line of sight in the game's depth (sharp edges); 0 = the\n"
    "# grid's alone; 2 = as 1, the pixels it could not settle painted magenta; 3 = as 1, the depth shown over the\n"
    "# picture (grey, near light: it must sit on its objects) (tests).\n"
    "reprojection_refine = 0\n"
    "# reprojection_edges 1 = near things move rigidly over the background as the head moves (their edges no\n"
    "# longer stretched; only with reprojection_refine = 0); 0 = off (as 2.0); 2 = as 1, the edges tinted (tests).\n"
    "reprojection_edges = 1\n"
    "# reprojection_grid 1 = the reprojection's grid as fine as the game's depth (no grid seen at lower\n"
    "# resolutions); 0 = the fixed grid of 2.1.\n"
    "reprojection_grid = 1\n"
    "# reprojection_edge_mode (with reprojection_edges): 1 = fine edges (each pixel at a near thing's edge found\n"
    "# along its line of sight in the game's depth: sharp, the gap behind it filled with the background); 0 = the\n"
    "# cut of 2.2 (the near thing cut out and moved over the background).\n"
    "reprojection_edge_mode = " WQR_STRINGIFY(WQR_EDGE_MODE_DEFAULT) "\n";

// The Rendimiento presets (perf_preset): the keys each sets when chosen, in xr.ini's form.
const char* const kPresetNames[] = {"personal", "ahorro", "equilibrado", "maximo"};
struct PresetKey {
    const char* key;
    const char* value[3];  // ahorro, equilibrado, maximo
};
const PresetKey kPresetKeys[] = {
    {"refresh", {"72", "72", "90"}},
    {"stereo_refresh", {"72", "72", "90"}},
    {"window_refresh", {"72", "72", "90"}},
    {"diorama_refresh", {"72", "72", "90"}},
    {"cpu_low", {"1", "0", "0"}},  // only Ahorro sets the CPU's level (updatePerformance)
    {"resolution", {"864", "1080", "1512"}},
    {"stereo_resolution", {"756", "918", "756"}},  // maximo: 3D at 1404 lines kept the GPU at 99%
    {"diorama_resolution", {"864", "1080", "1728"}},  // 2.5 (eye_aspect): maximo 1728 (1512 before)
    {"window_resolution", {"756", "864", "1296"}},  // 2.4.1: at most 1296 (1404 before)
    {"bubble_span", {"25", "30", "40"}},
    {"window_draw_distance", {"250", "300", "800"}},
    {"npc_draw_distance", {"10", "10", "90"}},
};

// 1..3 for a preset's name, 0 (personal) for anything else
int presetIndex(const char* v) {
    if (!strcmp(v, "ahorro")) return 1;
    if (!strcmp(v, "equilibrado")) return 2;
    if (!strcmp(v, "maximo") || !strcmp(v, "máximo")) return 3;
    return 0;
}

// The value preset `preset` (1..3) gives `key`, or nullptr when it does not set it
const char* presetValue(int preset, const char* key) {
    if (preset < 1 || preset > 3) return nullptr;
    for (const PresetKey& k : kPresetKeys)
        if (!strcmp(k.key, key) || (!strcmp(k.key, "bubble_span") && !strcmp(key, "table_span")))
            return k.value[preset - 1];
    return nullptr;
}

// 1.5: the world's scale a reset gives the model: the Rendimiento preset's when one is chosen (so the
// reset keeps it), else the default
float resetSpan(int preset) {
    const char* v = presetValue(preset, "bubble_span");
    return v != nullptr ? float(atof(v)) : Settings{}.tableSpan;
}

void applySetting(Settings& s, const char* key, const char* v) {
    const float f = (float)atof(v);
    const bool on = !(!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "no") || !strcmp(v, "false"));
    if (!strcmp(key, "distance")) s.distance = clampf(f, 0.5f, 30.0f);
    else if (!strcmp(key, "width")) s.width = clampf(f, 0.5f, 40.0f);
    else if (!strcmp(key, "screen_scale")) s.screenScale = clampf(f, 0.25f, 20.0f);
    else if (!strcmp(key, "screen_cam_depth")) s.screenCamDepth = clampf(f, -kScreenCamMax, kScreenCamMax);
    else if (!strcmp(key, "height")) s.height = clampf(f, -10.0f, 10.0f);
    else if (!strcmp(key, "screen_x")) s.screenX = clampf(f, -10.0f, 10.0f);
    else if (!strcmp(key, "screen_yaw")) s.screenYaw = std::remainder(f, 360.0f);  // -180..180
    else if (!strcmp(key, "screen_frame")) s.screenFrame = on;
    else if (!strcmp(key, "passthrough")) s.passthrough = on;
    else if (!strcmp(key, "perf_preset")) s.perfPreset = presetIndex(v);
    else if (!strcmp(key, "refresh")) s.refresh = int(f);
    else if (!strcmp(key, "stereo_refresh")) s.stereoRefresh = int(f);
    else if (!strcmp(key, "window_refresh")) s.windowRefresh = int(f);
    else if (!strcmp(key, "diorama_refresh")) s.dioramaRefresh = int(f);
    else if (!strcmp(key, "stereo")) s.stereo = on;
    else if (!strcmp(key, "stereo_strength")) s.stereoStrength = clampf(f, 0.0f, 0.30f);
    else if (!strcmp(key, "stereo_focus")) s.stereoFocus = clampf(f, 1.0f, 2500.0f);
    else if (!strcmp(key, "bow_stereo_strength")) s.bowStereoStrength = clampf(f, 0.0f, 0.30f);
    else if (!strcmp(key, "resolution")) s.resolution = f <= 0.0f ? 0 : int(clampf(f, 480.0f, 2400.0f));
    else if (!strcmp(key, "diorama_resolution")) s.dioramaResolution = f <= 0.0f ? 0 : int(clampf(f, 480.0f, 2400.0f));
    else if (!strcmp(key, "stereo_resolution")) s.stereoResolution = f <= 0.0f ? 0 : int(clampf(f, 480.0f, 2400.0f));
    else if (!strcmp(key, "window_resolution")) s.windowResolution = f <= 0.0f ? kWindowResolutionMax : int(clampf(f, 480.0f, float(kWindowResolutionMax)));
    else if (!strcmp(key, "window_res_by_size")) s.windowResBySize = on;
    else if (!strcmp(key, "cpu_low")) s.cpuLow = on;
    else if (!strcmp(key, "mode")) {
        s.diorama = !strcmp(v, "maqueta") || !strcmp(v, "diorama") || !strcmp(v, "table");
        s.immersive = !strcmp(v, "inmersivo") || !strcmp(v, "immersive");
        s.window = s.immersive || !strcmp(v, "ventana") || !strcmp(v, "window");
        if (!strcmp(v, "pantalla3d")) s.stereo = true;  // (the file's mode = pantalla leaves stereo as it says)
    }
    else if (!strcmp(key, "shape")) s.sphere = strcmp(v, "caja") != 0 && strcmp(v, "box") != 0 && strcmp(v, "table") != 0;
    else if (!strcmp(key, "bubble_size")) s.tableWidth = clampf(f, 0.2f, 4.0f);
    else if (!strcmp(key, "bubble_span") || !strcmp(key, "table_span")) s.tableSpan = clampf(f, 2.0f, 500.0f);
    else if (!strcmp(key, "bubble_distance") || !strcmp(key, "table_distance")) s.tableDistance = clampf(f, 0.2f, 5.0f);
    else if (!strcmp(key, "bubble_height") || !strcmp(key, "table_height")) s.tableHeight = clampf(f, -1.0f, 2.0f);
    else if (!strcmp(key, "bubble_fade") || !strcmp(key, "table_fade")) s.tableFade = clampf(f, 0.0f, 1.0f);
    else if (!strcmp(key, "view_relative")) s.viewRelative = on;
    else if (!strcmp(key, "bubble_x")) s.tableX = clampf(f, -5.0f, 5.0f);
    else if (!strcmp(key, "bubble_yaw")) s.tableYaw = std::remainder(f, 360.0f);  // -180..180
    else if (!strcmp(key, "table_width")) s.tableWidth = clampf(f, 20.0f, 400.0f) / 100.0f;
    else if (!strcmp(key, "table_depth")) s.tableDepth = clampf(f, 20.0f, 400.0f) / 100.0f;
    else if (!strcmp(key, "table_follow_yaw")) s.tableFollowYaw = on;
    else if (!strcmp(key, "hud_width")) s.hudWidth = clampf(f, 0.2f, 3.0f);
    else if (!strcmp(key, "auto_screen")) s.autoScreen = on;
    else if (!strcmp(key, "window_hud_on")) s.windowHudOn = on;
    else if (!strcmp(key, "cine_only")) s.cineScreen = on;
    else if (!strcmp(key, "language")) s.language = !strcmp(v, "es") ? 0 : !strcmp(v, "fr") ? 2 : 1;
    else if (!strcmp(key, "talk_zoom_on")) s.talkZoomOn = on;
    else if (!strcmp(key, "talk_zoom")) s.talkZoom = clampf(f, 0.1f, 1.0f);
    else if (!strcmp(key, "talk_screen")) s.talkScreen = on;
    else if (!strcmp(key, "seethrough_on")) s.seeThroughOn = on;
    else if (!strcmp(key, "seethrough_radius")) s.seeThroughRadius = clampf(f, 0.3f, 5.0f);
    else if (!strcmp(key, "window_draw_distance")) s.windowDrawDistance = clampf(f, 100.0f, 10000.0f);
    else if (!strcmp(key, "npc_draw_distance")) s.npcDrawDistance = f <= 0.0f ? 0.0f : clampf(f, 10.0f, 1000.0f);
    else if (!strcmp(key, "vegetation_adaptive")) s.vegAdaptive = on;
    else if (!strcmp(key, "vegetation_min")) s.vegMin = clampf(f, 10.0f, 100.0f);
    else if (!strcmp(key, "vegetation_max")) s.vegMax = clampf(f, 20.0f, 1000.0f);
    else if (!strcmp(key, "palm_draw_distance")) s.palmDrawDistance = f <= 0.0f ? 0.0f : clampf(f, 20.0f, 1000.0f);
    else if (!strcmp(key, "dynres")) s.dynres = on;
    else if (!strcmp(key, "dynres_low_fps")) s.dynresLowFps = clampf(f, 10.0f, 30.0f);
    else if (!strcmp(key, "dynres_high_fps")) s.dynresHighFps = clampf(f, 10.0f, 30.0f);
    else if (!strcmp(key, "dynres_min")) s.dynresMin = clampf(f, 0.5f, 1.0f);
    else if (!strcmp(key, "dynres_down_s")) s.dynresDownS = clampf(f, 1.0f, 10.0f);
    else if (!strcmp(key, "dynres_up_s")) s.dynresUpS = clampf(f, 3.0f, 60.0f);
    else if (!strcmp(key, "dynres_drop2_fps")) s.dynresDrop2Fps = clampf(f, 5.0f, 30.0f);
    else if (!strcmp(key, "dynres_floor_lines")) s.dynresFloorLines = int(clampf(f, 480.0f, 1080.0f));
    else if (!strcmp(key, "thermal_dynres")) s.thermalDynres = on;
    else if (!strcmp(key, "thermal_headroom_high")) s.thermalHeadroomHigh = clampf(f, 0.3f, 1.5f);
    else if (!strcmp(key, "thermal_headroom_low")) s.thermalHeadroomLow = clampf(f, 0.1f, 1.4f);
    else if (!strcmp(key, "thermal_min")) s.thermalMin = clampf(f, 0.5f, 1.0f);
    else if (!strcmp(key, "special_window")) s.specialWindow = on;
    else if (!strcmp(key, "special_zoom")) s.specialZoom = clampf(f, 0.1f, 1.0f);
    else if (!strcmp(key, "birds_free")) s.birdsFree = on;
    else if (!strcmp(key, "bird_range")) s.birdRange = clampf(f, 1.0f, 8.0f);
    else if (!strcmp(key, "ambient")) s.ambient = on;
    else if (!strcmp(key, "ambient_range")) s.ambientRange = clampf(f, 0.3f, 10.0f);
    else if (!strcmp(key, "ambient_test")) s.ambientTestLink = !strcmp(v, "link");
    else if (!strcmp(key, "ambient_mask")) s.ambientMask = on;
    else if (!strcmp(key, "ambient_move")) s.ambientMove = on;
    else if (!strcmp(key, "update_check_start")) s.updateAtStart = on;
    else if (!strcmp(key, "ambient_flowers")) s.ambientFlowers = on;
    else if (!strcmp(key, "immersive_link")) s.immersiveLink = clampf(f, 0.3f, 1.0f);
    else if (!strcmp(key, "immersive_depth")) s.immersiveDepth = clampf(f, -5.0f, 5.0f);
    else if (!strcmp(key, "immersive_lift")) s.immersiveLift = clampf(f, -kWindowLiftMax, kWindowLiftMax);
    else if (!strcmp(key, "immersive_resolution")) s.immersiveResolution = f <= 0.0f ? 0 : int(clampf(f, 480.0f, 2400.0f));
    else if (!strcmp(key, "eye_aspect")) s.eyeAspect = on;
    else if (!strcmp(key, "gpu_gate")) s.gpuGate = on;
    else if (!strcmp(key, "gpu_gate_ms")) s.gpuGateMs = clampf(f, 1.0f, 30.0f);
    else if (!strcmp(key, "roof_open")) s.roofOpen = on;
    // 1.6: down to 0 (without the room, wq_sky.cpp's virtual beach); over the room still 0.3 at least (runFrame)
    else if (!strcmp(key, "roof_wall")) s.roofWall = clampf(f, 0.0f, 2.0f);
    else if (!strcmp(key, "roof_radius")) s.roofRadius = clampf(f, 1.0f, 8.0f);
    else if (!strcmp(key, "ambient_anchor")) s.ambientWorld = strcmp(v, "camera") != 0;
    else if (!strcmp(key, "ambient_x")) s.ambientX = clampf(f, -10.0f, 10.0f);
    else if (!strcmp(key, "ambient_y")) s.ambientY = clampf(f, -10.0f, 10.0f);
    else if (!strcmp(key, "ambient_z")) s.ambientZ = clampf(f, -10.0f, 10.0f);
    else if (!strcmp(key, "ambient_yaw")) s.ambientYaw = std::remainder(f, 360.0f);
    else if (!strcmp(key, "ambient_scale")) s.ambientScale = clampf(f, 0.1f, 10.0f);
    else if (!strcmp(key, "dialogue_back")) s.dialogueBack = clampf(f, -1.0f, 3.0f);
    else if (!strcmp(key, "window_width")) s.windowWidth = clampf(f, 0.3f, kWindowMaxWidth);
    else if (!strcmp(key, "window_distance")) s.windowDistance = clampf(f, 0.3f, 10.0f);
    else if (!strcmp(key, "window_height")) s.windowHeight = clampf(f, -3.0f, 3.0f);
    else if (!strcmp(key, "window_x")) s.windowX = clampf(f, -5.0f, 5.0f);
    else if (!strcmp(key, "window_yaw")) s.windowYaw = std::remainder(f, 360.0f);  // -180..180
    else if (!strcmp(key, "window_scale")) s.windowScale = clampf(f, 0.1f, 100.0f);
    else if (!strcmp(key, "window_lift")) s.windowLift = clampf(f, -kWindowLiftMax, kWindowLiftMax);
    else if (!strcmp(key, "window_depth")) s.windowDepth = clampf(f, 0.05f, 5.0f);
    else if (!strcmp(key, "window_popout_on")) s.windowPopoutOn = on;
    else if (!strcmp(key, "window_popout")) s.windowPopout = clampf(f, 0.0f, 3.0f);
    else if (!strcmp(key, "special_scenes")) s.specialScenes = on;
    else if (!strcmp(key, "window_depth_special")) s.windowDepthSpecial = clampf(f, 0.1f, 5.0f);
    else if (!strcmp(key, "window_popout_special")) s.windowPopoutSpecial = clampf(f, 0.0f, 5.0f);
    else if (!strcmp(key, "window_fade")) s.windowFade = clampf(f, 0.0f, 0.5f);
    else if (!strcmp(key, "window_vignette")) s.windowVignette = on;
    else if (!strcmp(key, "reprojection")) s.reprojection = !on ? 0 : f >= 2.0f ? 2 : 1;
    else if (!strcmp(key, "reprojection_refine")) s.reprojectionRefine = !on ? 0 : f >= 3.0f ? 3 : f >= 2.0f ? 2 : 1;
    else if (!strcmp(key, "reprojection_edges")) s.reprojectionEdges = !on ? 0 : f >= 2.0f ? 2 : 1;
    else if (!strcmp(key, "reprojection_grid")) s.reprojectionGrid = on ? 1 : 0;
    else if (!strcmp(key, "reprojection_edge_mode")) s.reprojectionEdgeMode = on ? 1 : 0;
    else if (!strcmp(key, "window_hud_scale")) s.windowHudScale = clampf(f, 0.2f, 5.0f);
    else if (!strcmp(key, "window_hud_move")) s.windowHudMove = on;
    else if (!strcmp(key, "window_hud_pose")) {
        float x = 0, y = 0, z = 0, yaw = 0;
        if (sscanf(v, "%f,%f,%f,%f", &x, &y, &z, &yaw) == 4) {
            s.windowHudPose[0] = clampf(x, -5.0f, 5.0f);
            s.windowHudPose[1] = clampf(y, -5.0f, 5.0f);
            s.windowHudPose[2] = clampf(z, -5.0f, 5.0f);
            s.windowHudPose[3] = clampf(yaw, -180.0f, 180.0f);
        }
    } else if (!strcmp(key, "hud_pose")) {
        float x = 0, y = 0, z = 0, yaw = 0;
        if (sscanf(v, "%f,%f,%f,%f", &x, &y, &z, &yaw) == 4) {
            s.hudPose[0] = clampf(x, -10.0f, 10.0f);
            s.hudPose[1] = clampf(y, -10.0f, 10.0f);
            s.hudPose[2] = clampf(z, -10.0f, 10.0f);
            s.hudPose[3] = yaw;
        }
    } else if (!strcmp(key, "panel_offset")) {
        float x = 0, y = 0, z = 0;
        if (sscanf(v, "%f,%f,%f", &x, &y, &z) == 3) {
            s.panelOffset[0] = clampf(x, -3.0f, 3.0f);
            s.panelOffset[1] = clampf(y, -2.0f, 2.0f);
            s.panelOffset[2] = clampf(z, -3.0f, -0.3f);
        }
    } else if (!strcmp(key, "dialogue_offset")) {
        float x = 0, y = 0, z = 0;
        if (sscanf(v, "%f,%f,%f", &x, &y, &z) == 3) {
            s.dialogueOffset[0] = clampf(x, -5.0f, 5.0f);
            s.dialogueOffset[1] = clampf(y, -5.0f, 5.0f);
            s.dialogueOffset[2] = clampf(z, -5.0f, 5.0f);
        }
    }
}

// The window's lines for its width (window_resolution `base`), with a hysteresis around the steps'
// edges (2% of the width) from `current` (0: none), so a width held near an edge does not flip.
int windowLines(int base, float width, int current) {
    if (base <= 0) return base;
    // up to the reference width all of base: no step's edge to hold off there (the hysteresis below
    // would keep it one step short, as step(base / 1.02) is, after a shrink or a higher base)
    if (width <= kWindowRefWidth) return base;
    const int lowest = std::min(base, kWindowMinLines);
    auto step = [&](float target) {  // the highest step at or below target
        if (target >= float(base)) return base;
        const int n = int(std::ceil((float(base) - target) / float(kWindowStep) - 1e-4f));
        return std::max(lowest, base - n * kWindowStep);
    };
    const float target = width <= kWindowRefWidth ? float(base) : float(base) * kWindowRefWidth / width;
    if (current <= 0) return step(target);
    const int down = step(target * 1.02f), up = step(target / 1.02f);
    if (down < current) return down;
    if (up > current) return up;
    return current;
}

// The window's lines (window_resolution `base`): all of them, or fewer as it grows with window_res_by_size
// (windowLines); the immersive mode's always all
int windowLinesOf(const Settings& s, int base, int current) {
    return s.immersive || !s.windowResBySize ? base : windowLines(base, s.windowWidth, current);
}

// The resolution key of the mode in effect (the window, the giant screen in 3D, or the rest), and its lines
std::atomic_bool s_introFlat{false};  // wq_xr_set_intro_flat: the title on the flat giant screen
std::atomic_bool s_cineScreen{false};  // wq_xr_set_cine_screen (1.1.8): a cutscene on the giant screen, in 3D
// the immersive mode's laser (wq_xr_laser_ray, wq_xr_set_laser)
std::atomic_bool s_laserOn{false};
std::atomic<float> s_laserLength{0.0f};
std::mutex s_laserLock;
float s_laserRay[6] = {};
bool s_laserValid = false;
std::atomic_bool s_bowScreen{false};
// 2.5: aiming in the window (not the immersive mode): the laser near the window's edges turns the game camera, as
// the left stick (the aim's) would: x right, y up (OpenXR's), 0 while it is not near them
std::atomic<float> s_aimTurnX{0.0f}, s_aimTurnY{0.0f};
std::atomic_bool s_aimInvert{false};  // 2.5: COS_AIM_INVERT_Y (wq_xr_set_aim_invert): the stick up looks up
// 2.5 (gpu_gate): a copy of the sync file of the frame the headset took and waits for (-1: none waited for), for the
// game's thread to wait on (wq_xr_gpu_gate); the waits' count and time, logged with the frames
std::mutex s_gateLock;
int s_gateFd = -1;
std::atomic<uint32_t> s_gateWaits{0}, s_gateTimeouts{0};
std::atomic<uint64_t> s_gateWaitNs{0};
void setGateFd(int fd) {
    const int copy = fd >= 0 ? dup(fd) : -1;
    std::lock_guard lock{s_gateLock};
    if (s_gateFd >= 0) close(s_gateFd);
    s_gateFd = copy;
}  // wq_xr_set_bow_screen (1.2.1): aiming the bow, on the giant screen
// 2.5 (eye_aspect): the head's frustum's width / height (locateHead), and the game window's (Aurora's surface,
// the shape the game's 2D is drawn for), given by the game (wq_xr_eye_aspect); 0 until known
std::atomic<float> s_headAspect{0.0f};
std::atomic<float> s_windowAspect{0.0f};
std::atomic_bool s_focusedShared{false};  // 2.5: the session focused (wq_xr_focused), from the XR thread's events
// 1.6: the eye switch's picture from the game (wq_xr_set_eye_texture): its four frames as RGBA8, w x h, and
// whether they changed since the layer last copied them; and its presses (wq_xr_eye_presses)
std::mutex s_eyeLock;
std::vector<uint8_t> s_eyePixels[4];
int s_eyeW = 0, s_eyeH = 0;
bool s_eyeDirty = false;
std::atomic<int> s_eyePresses{0};
std::atomic_bool s_eyeOpened{false};
// The giant screen in 3D: as the mode says (Pantalla 3D or Pantalla); a cutscene shown on it from the window or
// the model (cine_only, "Cinemáticas en pantalla 3D") always, as those modes have no 3D row of their own (1.1.9).
bool screenStereo(const Settings& s) { return s.stereo || (s_cineScreen.load() && (s.window || s.diorama)); }
const char* activeResolutionKey(const Settings& s) {
    // the title screen (intro_2d): the flat giant screen's, whatever the mode (the scene that ran slow)
    if (s_introFlat.load()) return "resolution";
    // a cutscene on the giant screen (cine_only): the screen's 3D resolution, not the model's or the window's
    if (s_cineScreen.load()) return screenStereo(s) ? "stereo_resolution" : "resolution";
    return s.immersive ? "immersive_resolution" : s.window ? "window_resolution" : s.diorama ? "diorama_resolution" : s.stereo ? "stereo_resolution" : "resolution";
}
int resolutionOf(const Settings& s, const char* key) {
    const int v = !strcmp(key, "immersive_resolution") ? s.immersiveResolution
                  : !strcmp(key, "window_resolution") ? s.windowResolution
                  : !strcmp(key, "stereo_resolution") ? s.stereoResolution
                  : !strcmp(key, "diorama_resolution") ? s.dioramaResolution
                                                      : s.resolution;
    // the window without a key of its own: resolution's, at most kWindowResolutionMax as its own is
    if (v < 0 && !strcmp(key, "window_resolution") && (s.resolution <= 0 || s.resolution > kWindowResolutionMax))
        return kWindowResolutionMax;
    return v < 0 ? s.resolution : v;
}
int activeResolution(const Settings& s) { return resolutionOf(s, activeResolutionKey(s)); }
// The refresh rate's key of the mode in xr.ini (1.1.9), and its Hz. By the mode alone: a cutscene or the
// title on the giant screen does not change the headset's rate for a moment.
const char* activeRefreshKey(const Settings& s) {
    return s.window ? "window_refresh" : s.diorama ? "diorama_refresh" : s.stereo ? "stereo_refresh" : "refresh";
}
int refreshOf(const Settings& s, const char* key) {
    const int v = !strcmp(key, "window_refresh") ? s.windowRefresh
                  : !strcmp(key, "stereo_refresh") ? s.stereoRefresh
                  : !strcmp(key, "diorama_refresh") ? s.dioramaRefresh
                                                    : s.refresh;
    return v < 0 ? s.refresh : v;
}
int activeRefresh(const Settings& s) { return refreshOf(s, activeRefreshKey(s)); }
// The lines the window draws with now (wq_xr_resolution), for the size's label; 0 outside the window
std::atomic_int s_windowLines{0};

// The value in effect of an xr.ini key (the settings panel's), as the file would hold it.
std::string settingValue(const Settings& s, const char* key) {
    char b[48];
    auto num = [&](float v) {
        snprintf(b, sizeof b, "%g", v);
        return std::string(b);
    };
    auto flag = [](bool v) { return std::string(v ? "1" : "0"); };
    // (mode = pantalla with stereo = 1, as older files have it too: Pantalla 3D)
    if (!strcmp(key, "mode")) return s.immersive ? "inmersivo" : s.window ? "ventana" : s.diorama ? "maqueta" : s.stereo ? "pantalla3d" : "pantalla";
    if (!strcmp(key, "shape")) return s.sphere ? "esfera" : "caja";
    if (!strcmp(key, "perf_preset")) return kPresetNames[s.perfPreset];
    if (!strcmp(key, "refresh") || !strcmp(key, "stereo_refresh") || !strcmp(key, "window_refresh") ||
        !strcmp(key, "diorama_refresh"))
        return num(float(refreshOf(s, key)));
    // the options menu's Frecuencia: the current mode's (wq_xr_set)
    if (!strcmp(key, "mode_refresh")) return num(float(activeRefresh(s)));
    if (!strcmp(key, "cpu_low")) return flag(s.cpuLow);
    if (!strcmp(key, "window_res_by_size")) return flag(s.windowResBySize);
    if (!strcmp(key, "eye_aspect")) return flag(s.eyeAspect);
    if (!strcmp(key, "gpu_gate")) return flag(s.gpuGate);
    if (!strcmp(key, "gpu_gate_ms")) return num(s.gpuGateMs);
    if (!strcmp(key, "resolution") || !strcmp(key, "stereo_resolution") || !strcmp(key, "window_resolution") ||
        !strcmp(key, "immersive_resolution") ||
        !strcmp(key, "diorama_resolution"))
        return num(float(resolutionOf(s, key)));
    if (!strcmp(key, "auto_screen")) return flag(s.autoScreen);
    if (!strcmp(key, "window_hud_on")) return flag(s.windowHudOn);
    if (!strcmp(key, "window_hud_scale")) return num(s.windowHudScale);
    if (!strcmp(key, "window_hud_move")) return flag(s.windowHudMove);
    if (!strcmp(key, "cine_only")) return flag(s.cineScreen);
    if (!strcmp(key, "language")) return s.language == 0 ? "es" : s.language == 2 ? "fr" : "en";
    if (!strcmp(key, "talk_zoom_on")) return flag(s.talkZoomOn);
    if (!strcmp(key, "talk_zoom")) return num(s.talkZoom);
    if (!strcmp(key, "talk_screen")) return flag(s.talkScreen);
    if (!strcmp(key, "seethrough_on")) return flag(s.seeThroughOn);
    if (!strcmp(key, "seethrough_radius")) return num(s.seeThroughRadius);
    if (!strcmp(key, "window_draw_distance")) return num(s.windowDrawDistance);
    if (!strcmp(key, "npc_draw_distance")) return num(s.npcDrawDistance);
    if (!strcmp(key, "vegetation_adaptive")) return flag(s.vegAdaptive);
    if (!strcmp(key, "vegetation_min")) return num(s.vegMin);
    if (!strcmp(key, "vegetation_max")) return num(s.vegMax);
    if (!strcmp(key, "palm_draw_distance")) return num(s.palmDrawDistance);
    if (!strcmp(key, "dynres")) return flag(s.dynres);
    if (!strcmp(key, "dynres_low_fps")) return num(s.dynresLowFps);
    if (!strcmp(key, "dynres_high_fps")) return num(s.dynresHighFps);
    if (!strcmp(key, "dynres_min")) return num(s.dynresMin);
    if (!strcmp(key, "dynres_down_s")) return num(s.dynresDownS);
    if (!strcmp(key, "dynres_up_s")) return num(s.dynresUpS);
    if (!strcmp(key, "dynres_drop2_fps")) return num(s.dynresDrop2Fps);
    if (!strcmp(key, "dynres_floor_lines")) return num(float(s.dynresFloorLines));
    if (!strcmp(key, "thermal_dynres")) return flag(s.thermalDynres);
    if (!strcmp(key, "thermal_headroom_high")) return num(s.thermalHeadroomHigh);
    if (!strcmp(key, "thermal_headroom_low")) return num(s.thermalHeadroomLow);
    if (!strcmp(key, "thermal_min")) return num(s.thermalMin);
    if (!strcmp(key, "special_window")) return flag(s.specialWindow);
    if (!strcmp(key, "special_zoom")) return num(s.specialZoom);
    if (!strcmp(key, "birds_free")) return flag(s.birdsFree);
    if (!strcmp(key, "bird_range")) return num(s.birdRange);
    if (!strcmp(key, "ambient")) return flag(s.ambient);
    if (!strcmp(key, "ambient_range")) return num(s.ambientRange);
    if (!strcmp(key, "ambient_test")) return s.ambientTestLink ? "link" : "seagull";
    if (!strcmp(key, "ambient_mask")) return flag(s.ambientMask);
    if (!strcmp(key, "ambient_move")) return flag(s.ambientMove);
    if (!strcmp(key, "update_check_start")) return flag(s.updateAtStart);
    if (!strcmp(key, "ambient_flowers")) return flag(s.ambientFlowers);
    if (!strcmp(key, "immersive_link")) return num(s.immersiveLink);
    if (!strcmp(key, "immersive_depth")) return num(s.immersiveDepth);
    if (!strcmp(key, "immersive_lift")) return num(s.immersiveLift);
    if (!strcmp(key, "roof_open")) return flag(s.roofOpen);
    if (!strcmp(key, "roof_wall")) return num(s.roofWall);
    if (!strcmp(key, "roof_radius")) return num(s.roofRadius);
    if (!strcmp(key, "ambient_anchor")) return s.ambientWorld ? "world" : "camera";
    if (!strcmp(key, "ambient_x")) return num(s.ambientX);
    if (!strcmp(key, "ambient_y")) return num(s.ambientY);
    if (!strcmp(key, "ambient_z")) return num(s.ambientZ);
    if (!strcmp(key, "ambient_yaw")) return num(s.ambientYaw);
    if (!strcmp(key, "ambient_scale")) return num(s.ambientScale);
    if (!strcmp(key, "stereo_strength")) return num(s.stereoStrength);
    if (!strcmp(key, "stereo_focus")) return num(s.stereoFocus);
    if (!strcmp(key, "passthrough")) return flag(s.passthrough);
    if (!strcmp(key, "stereo")) return flag(s.stereo);
    if (!strcmp(key, "distance")) return num(s.distance);
    if (!strcmp(key, "width")) return num(s.width);
    if (!strcmp(key, "screen_scale")) return num(s.screenScale);
    if (!strcmp(key, "screen_cam_depth")) return num(s.screenCamDepth);
    if (!strcmp(key, "bow_stereo_strength")) return num(s.bowStereoStrength);
    if (!strcmp(key, "height")) return num(s.height);
    if (!strcmp(key, "screen_x")) return num(s.screenX);
    if (!strcmp(key, "screen_yaw")) return num(s.screenYaw);
    if (!strcmp(key, "screen_frame")) return flag(s.screenFrame);
    if (!strcmp(key, "bubble_size")) return num(s.tableWidth);
    if (!strcmp(key, "bubble_span")) return num(s.tableSpan);
    if (!strcmp(key, "bubble_distance")) return num(s.tableDistance);
    if (!strcmp(key, "bubble_height")) return num(s.tableHeight);
    if (!strcmp(key, "bubble_fade")) return num(s.tableFade);
    if (!strcmp(key, "hud_width")) return num(s.hudWidth);
    if (!strcmp(key, "dialogue_back")) return num(s.dialogueBack);
    if (!strcmp(key, "table_follow_yaw")) return flag(s.tableFollowYaw);
    if (!strcmp(key, "view_relative")) return flag(s.viewRelative);
    if (!strcmp(key, "window_width")) return num(s.windowWidth);
    if (!strcmp(key, "window_distance")) return num(s.windowDistance);
    if (!strcmp(key, "window_height")) return num(s.windowHeight);
    if (!strcmp(key, "window_scale")) return num(s.windowScale);
    if (!strcmp(key, "window_lift")) return num(s.windowLift);
    if (!strcmp(key, "window_depth")) return num(s.windowDepth);
    if (!strcmp(key, "window_popout_on")) return flag(s.windowPopoutOn);
    if (!strcmp(key, "window_popout")) return num(s.windowPopout);
    if (!strcmp(key, "special_scenes")) return flag(s.specialScenes);
    if (!strcmp(key, "window_depth_special")) return num(s.windowDepthSpecial);
    if (!strcmp(key, "window_popout_special")) return num(s.windowPopoutSpecial);
    if (!strcmp(key, "window_fade")) return num(s.windowFade);
    if (!strcmp(key, "window_vignette")) return flag(s.windowVignette);
    if (!strcmp(key, "reprojection")) return s.reprojection == 2 ? "2" : flag(s.reprojection > 0);
    if (!strcmp(key, "reprojection_refine")) return s.reprojectionRefine >= 2 ? std::to_string(s.reprojectionRefine) : flag(s.reprojectionRefine > 0);
    if (!strcmp(key, "reprojection_edges")) return s.reprojectionEdges == 2 ? "2" : flag(s.reprojectionEdges > 0);
    if (!strcmp(key, "reprojection_grid")) return flag(s.reprojectionGrid > 0);
    if (!strcmp(key, "reprojection_edge_mode")) return flag(s.reprojectionEdgeMode > 0);
    return std::string();
}

// ---- State ---------------------------------------------------------------------------------------

struct Cached {  // an Aurora buffer as a GL texture
    AHardwareBuffer* buffer = nullptr;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
};

struct Xr {
    JavaVM* vm = nullptr;
    jobject activity = nullptr;  // global reference, kept for the run
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    bool hasRefreshRate = false, hasPassthrough = false;

    // EGL: a context of our own on a 16x16 pbuffer
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface pbuffer = EGL_NO_SURFACE;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC nativeClientBuffer = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLWAITSYNCKHRPROC waitSync = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC clientWaitSync = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;

    XrSession session = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false, focused = false, exiting = false;
    XrSpace space = XR_NULL_HANDLE;
    XrSpace stageSpace = XR_NULL_HANDLE;  // the room's floor (the ambience's crabs stand on it)
    XrFrameState frame{XR_TYPE_FRAME_STATE};

    // the screen
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    std::vector<GLuint> fbos;
    uint32_t screenW = 0, screenH = 0;
    bool srgb = false, haveScreen = false;
    // 2.5: the screen swapchain's eyes are the newest frame's (false: a captured frame's eyes went to the
    // reprojection only, wqr::lastPass stands in when it cannot reproject)
    bool eyesInScreen = true;
    // 2.5: the copy's GPU time (EXT_disjoint_timer_query): a ring of queries read when done, logged every 600 frames
    bool copyTimer = false, copyTimerChecked = false;
    GLuint copyQueries[4] = {};
    bool copyQueryCaptured[4] = {};
    uint32_t copyQueryNext = 0, copyQueryRead = 0;
    double copyMsAll[2] = {0.0, 0.0};  // [0] full copies, [1] the HUD alone (and the reprojection's capture)
    uint32_t copyCount[2] = {0, 0};
    bool sideBySide = false, stereoFrame = false;  // the swapchain's picture: two eyes wide, both eyes in it
    bool ambientFrame = false;  // Aurora patch 0034: two more eyes, the room's ambience (for frameTag)
    GLuint copyProg = 0;
    GLint copyULinear = -1;
    std::vector<Cached> cache;
    EGLSyncKHR pendingRead = EGL_NO_SYNC_KHR;  // the copy from the last taken buffer
    uint32_t frames = 0;
    uint32_t framesWithoutFence = 0;  // Aurora published them without a sync file: read unsynchronized
    uint32_t lastSerial = 0, skipped = 0;  // Aurora frames never taken (replaced by a newer one first)
    // 1.1.1: a frame taken while Aurora's GPU still draws it, copied once its fence signals; the headset
    // frames that found it still drawing, and the time frames waited so (copyNewestFrame)
    bool held = false;
    AuroraXrFrame heldFrame{};
    uint64_t heldSinceNs = 0, heldWaitNs = 0;
    uint32_t framesHeld = 0;

    // passthrough
    bool passthroughRunning = false;
    XrPassthroughFB passthrough = XR_NULL_HANDLE;
    XrPassthroughLayerFB passthroughLayer = XR_NULL_HANDLE;

    // controllers
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction move = XR_NULL_HANDLE, camera = XR_NULL_HANDLE;
    XrAction a = XR_NULL_HANDLE, b = XR_NULL_HANDLE, x = XR_NULL_HANDLE, y = XR_NULL_HANDLE;
    XrAction gripR = XR_NULL_HANDLE, start = XR_NULL_HANDLE;
    XrAction l3Click = XR_NULL_HANDLE;  // the left stick's click: the GC's D-pad up
    XrAction trigL = XR_NULL_HANDLE, trigR = XR_NULL_HANDLE;
    XrAction rumble = XR_NULL_HANDLE;
    XrAction handPose = XR_NULL_HANDLE, stickClick = XR_NULL_HANDLE;  // the diorama's grip drag
    XrSpace handSpace = XR_NULL_HANDLE;
    // the options menu's laser pointer
    XrAction aimPose = XR_NULL_HANDLE;
    XrSpace aimSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    float trig[2] = {0.0f, 0.0f};      // the triggers as read this frame
    bool trigDown[2] = {false, false};
    int activeHand = 1;                // the hand that last pulled its trigger
    bool menuWasOpen = false;
    XrPosef menuPose{};                // the menu's panel, placed when it opens (the diorama)
    bool clickDown = false;
    bool hoverWas = false;
    float mouseX = -1.0f, mouseY = -1.0f;
    XrSwapchain cursorSwapchain = XR_NULL_HANDLE, raySwapchain = XR_NULL_HANDLE;
    XrSwapchain laserDotSwapchain = XR_NULL_HANDLE;  // the immersive mode's red dot
    // the grips: the model moved by one hand, moved, turned and scaled by both, or a panel (the HUD's,
    // the dialogues') moved by the hand whose ray or grip is on it
    XrAction gripL = XR_NULL_HANDLE, handPoseL = XR_NULL_HANDLE;
    XrSpace handSpaceL = XR_NULL_HANDLE;
    bool gripDown[2] = {false, false};
    int grabbed[2] = {0, 0};  // the panel a hand holds: 1 the HUD, 2 the dialogues
    XrVector3f grabHand[2]{};
    float grabOffset[2][3]{};
    // the settings panel taken by a grip (wq_panel.cpp): the hand (-1 none), where it and the panel were
    bool panelGrip[2] = {false, false};
    int panelGrabHand = -1;
    XrVector3f panelGrabAt{}, panelGrabFrom{};
    int dragHands = 0;        // the hands on the model when its drag (re)started: 1 left, 2 right, 3 both
    bool dragging = false;
    // both hands sizing the room's ambience (1.0.7): taken away from the screen or the window (their
    // rays off it), as the model is sized
    bool dragAmbient = false;
    // with ambient_move (1.1.2): the grips closed with a hand's ray on the giant screen hold the screen,
    // otherwise the ambience (taken when the hands on it change)
    bool aimScreen = false;
    // the window's HUD held (windowHudGrips, 1.1.4): the hands on it, its pose and size then, the hands'
    // middle, heading and distance then, the right stick's click
    int whHands = 0;
    float whFrom[4] = {0, 0, 0, 0}, whScale = 1.0f, whHeading = 0.0f, whSpan = 0.0f;
    XrVector3f whHand{};
    bool whClickWas = false;
    bool grabWindow[2] = {false, false};  // the panel grab began in the window mode (the window's HUD)
    bool whTrigHold[2] = {false, false};  // its trigger kept from the game until let go
    // 2.5: the model's HUD held by both grips (hudBothGrips): moved by the hands' middle, sized (hud_width) by their
    // distance while both triggers are held too
    bool hbOn = false, hbSizing = false;
    float hbFrom[3] = {0, 0, 0}, hbWidth = 0.9f, hbSpan = 0.0f;
    XrVector3f hbMid{};
    bool trigWas[2] = {false, false};     // the trigger as updateGrips last saw it (its press, 1.1.5)
    // 1.6: the eye switch over the giant screen or the window (updateEyeSwitch, eyeSwitchLayers): where it
    // floated last frame (0 nowhere, 1 over the screen, 2 over the window), its pose, the right hand's ray on it
    // and how far, its trigger kept from the game until let go, and the frame shown (0 open .. 3 closed; -1 not
    // yet: it follows roof_open) and the one it steps to, a game frame a step
    int eyeAnchor = 0;
    XrPosef eyePose{};
    bool eyeAimed = false;
    float eyeHit = 0.0f;
    bool eyeTrigHold = false, eyeTrigWas = false;
    // 2.56: the update card on the frame (updateCardLayers, updateUpdateCard): shown this frame, its pose and size,
    // the right hand's ray on it, its trigger kept from the game, the text drawn into its texture
    bool cardShown = false, cardAimed = false, cardTrigHold = false, cardTrigWas = false;
    XrPosef cardPose{};
    float cardHit = 0.0f;
    uint64_t cardPressNs = 0;
    XrSwapchain cardSwapchain = XR_NULL_HANDLE;
    std::string cardDrawn;
    int eyeFrame = -1, eyeTarget = 0;
    uint64_t eyeStepNs = 0;
    XrSwapchain eyeSwapchain = XR_NULL_HANDLE;  // the four frames side by side
    int eyeTexW = 0, eyeTexH = 0;
    XrVector3f dragHand{};
    float dragHandYaw = 0.0f;
    float dragX = 0.0f, dragHeight = 0.0f, dragDistance = 0.0f, dragYaw = 0.0f;
    float dragSpan = 0.0f, dragSize = 0.0f, tickSize = 0.0f;  // both hands: their distance, the size then
    uint64_t sizeShownUntil = 0;                             // the size's label (ms, SDL_GetTicks)
    // the right stick with a grip held (updateGrips): what it scales (0 none, 1 the model's span, 2 the
    // window's scale, 3 the ambience, 4 the screen's width), its value at the last tick; and what the
    // label shows (0 the size both hands give, else the stick's)
    // labelWhat 5: the window's camera raised (window_lift); 9: the settings panel's combination (1.5, at start)
    int stickScale = 0, labelWhat = 0;
    bool stickLift = false;             // the left stick raised or lowered the window's camera (unsaved)
    bool stickDepth = false;            // the left stick changed the window's depth (unsaved)
    bool stickCam = false;              // the left stick moved the giant screen's camera (labelWhat 6; unsaved)
    bool stickBow = false;              // the right stick's scale 4 is the bow's depth (it began while aiming)
    bool stickHold = false;             // the aim ended with the stick in use: nothing scaled until the grips are let go
    bool stickHeldWas = false;          // a grip was held at the last look (1.5)
    bool stickOffAtGrip = false;        // the stick was off its centre as the grip closed: not a scale yet (1.5)
    float stickTick = 0.0f;
    bool flatWas = false;  // the title's flat screen, as the grips last saw it
    // the right stick's click: the game's Z when pressed with no grip held (a grip's: back in its place)
    bool r3Was = false, r3Z = false;
    XrSwapchain frameSwapchain = XR_NULL_HANDLE;  // the screen's wooden frame, drawn once
    bool clickWas = false;
    // the panels where they are shown this frame (for the grips and the rays)
    bool hudShown = false, dialogueShown = false;
    XrPosef hudPanel{}, dialoguePanel{};
    XrExtent2Df hudSize{}, dialogueSize{};
    // the settings panel
    bool panelReady = false;
    // the left grip + Y opens and closes it (panelAsked: updateGrips saw it, with what that grip took put
    // back); once it closes, the controller is not the game's until every trigger, grip and face button is
    // let go
    bool gripYWas = false, panelAsked = false, l3Was = false, comboHeld = false;
    // the GC's D-pad (1.1.6): a grip and a face button of the same hand (left: Y up, X down; right: B left,
    // A right). updatePad gives updateGrips the face buttons (face: A, B, X, Y); updateGrips sets dpad.
    // gripSnap/gripAt: the settings and the hand's pose when that hand's grip closed; gripCombo: the grip
    // made a D-pad (its grab cancelled), holding nothing until let go; faceHold: a face button kept from
    // the game until let go (pressed with its hand's grip held); dpadUntil: each direction's least (ns)
    bool face[4] = {false, false, false, false};
    bool faceWas[4] = {false, false, false, false};
    bool faceHold[4] = {false, false, false, false};
    bool dpad[4] = {false, false, false, false};  // up, down, left, right
    uint64_t dpadUntil[4] = {0, 0, 0, 0};
    bool gripCombo[2] = {false, false};
    XrPosef gripAt[2]{};
    Settings gripSnap[2];
    uint64_t gripNs[2] = {0, 0};  // when the grip closed (ns): still within kComboStillNs for the cancel
    uint64_t menuCloseUntil = 0;  // ns: the game's options menu closed by left grip + Y (its L+R+Z held until then)
    bool hasPerf = false;
    int perfApplied = -1;
    // the controllers' profiles the runtime lists (1.1.1): Quest 3 / 3S's Touch Plus, the Touch Pro
    bool hasTouchPlus = false, hasTouchPro = false;
    // the GPU's load (pollGpuBusy): the runtime's counter (XR_META_performance_metrics), else kgsl's
    bool hasPerfMetrics = false;
    XrPath gpuUtilPath = XR_NULL_PATH;
    PFN_xrQueryPerformanceMetricsCounterMETA queryCounter = nullptr;
    int kgslFd = -2;  // -2 not tried, -1 not readable
    uint64_t gpuPolledMs = 0;
    int refreshAsked = 0;  // the refresh setting last given to the runtime (setRefreshRate)
    XrPath hands[2] = {XR_NULL_PATH, XR_NULL_PATH};
    SDL_JoystickID padId = 0;
    SDL_Joystick* pad = nullptr;
    int rumbleNow = 0;

    Settings settings;
    char settingsPath[600] = "";
    time_t settingsTime = 0;
    time_t settingsChecked = 0;

    // the diorama: the swapchain's picture was drawn for head pose `frameTag`
    bool dioramaFrame = false;
    uint32_t frameTag = 0;
    bool hudFrame = false;  // the buffer's third part is the HUD's panel (Aurora patch 0026)
    GLint copyUAlpha = -1, copyUHud = -1, copyUFlat = -1;
};
Xr s;

// Shared with the game thread (wq_xr_head, wq_xr_table): the settings and the head poses of the last
// frames, each named by a tag, so a diorama frame is shown with the pose it was drawn for.
struct HeadSnap {
    WqXrHead head{};
    XrPosef eyes[2]{};
    // wq_xr_set_frame_view: the game drew this pose's frame through the window (the HUD goes over it),
    // and the frustum it drew it with, when not the head's (the window's, fitted to it): left, right,
    // down, up tangents
    bool windowFrame = false;
    bool fitted = false;
    float fit[4] = {0, 0, 0, 0};
    // reprojection (wq_reproj.cpp): the frame was drawn through the window with its mask (a window's frame, not the
    // immersive mode's), and the window then: its pose and half size (metres), as the game had them
    bool windowMask = false;
    XrPosef windowAt{};
    float windowHalf[2] = {0.0f, 0.0f};
};
std::mutex s_shared;
Settings s_sharedSettings;
bool s_sharedRunning = false;
constexpr int kHeadHistory = 64;
HeadSnap s_heads[kHeadHistory];
uint32_t s_nextTag = 1;

std::atomic_int s_rumbleWanted{0};  // set by SDL's thread (the virtual gamepad's Rumble)
std::atomic<float> s_camHeading{0.0f};  // wq_xr_set_camera_heading (the game thread)
std::atomic_bool s_camHeadingValid{false};
std::atomic_bool s_rotateStick{false};   // the player controls Link freely
std::atomic_bool s_dialogue{false};      // a message box is open
std::atomic_bool s_menuOpen{false};      // wq_xr_menu_state: the options menu
std::atomic<float> s_menuW{0.0f}, s_menuH{0.0f};
std::atomic_bool s_menuHovered{false};
// 1.5: the session stopped without the app ending (the headset taken off, its sleep, a system dialog such
// as USE_SCENE's): the game waits (wq_xr_paused, pc_frame.cpp) until the session runs again
std::atomic_bool s_paused{false};
float s_viewHeading = 0.0f;  // the player's view of the model, smoothed (the layer's thread)
bool s_viewHeadingValid = false;

bool ok(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    char name[XR_MAX_RESULT_STRING_SIZE] = "";
    if (s.instance) xrResultToString(s.instance, r, name);
    xrlog("%s failed: %d %s", what, int(r), name);
    return false;
}

XrPath toPath(const char* p) {
    XrPath path = XR_NULL_PATH;
    xrStringToPath(s.instance, p, &path);
    return path;
}

bool hasExtension(const std::vector<XrExtensionProperties>& exts, const char* name) {
    for (const XrExtensionProperties& e : exts)
        if (!strcmp(e.extensionName, name)) return true;
    return false;
}

std::atomic_bool s_settingsDirty{false};  // wq_xr_set wrote the file: read it now
std::atomic_bool s_cinematic{false};       // wq_xr_set_cinematic: the game runs an event (a cutscene)
// wq_xr_set_scene_3d (1.1.3): a cutscene or a dialogue, the Helmaroc King's demo, and the depth (game units)
// of the nearest character in the camera's view (0: none)
std::atomic_bool s_scene{false}, s_sceneKing{false};
std::atomic<float> s_sceneNear{0.0f};
std::atomic_bool s_special{false};         // wq_xr_set_special: a special scene, through the window
std::atomic_bool s_talk{false};            // wq_xr_set_talk: the bubble closes in on who talks
std::atomic<float> s_gpuBusy{-1.0f};        // wq_xr_gpu_busy (pollGpuBusy)
std::atomic<uint32_t> s_framesLost{0};      // wq_xr_frames_lost (copyNewestFrame's skipped)
std::atomic<uint32_t> s_framesShown{0};     // wq_xr_frames_shown (copyNewestFrame's copies)

uint64_t monotonicNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}
float s_stereoApplied[3] = {-1.0f, 0.0f, 0.0f};  // the screen's 3D as last given to Aurora: on, strength, focus
bool s_refreshDirty = false;               // the refresh rate changed while running

// 2.0: before the layer ends the game (the app closed, the session or the instance lost): the sound off at once,
// and the process ended in 2 s even if pc_exit waits on something (a game thread or Aurora blocked)
void quitGuard() {
    COSAISetPaused(true);
    std::thread([] {
        usleep(2000 * 1000);
        _exit(0);
    }).detach();
}

void readSettings(bool force) {
    const time_t now = time(nullptr);
    if (s_settingsDirty.exchange(false)) {
        force = true;
        s.settingsTime = 0;
    }
    if (!force && now == s.settingsChecked) return;
    s.settingsChecked = now;
    struct stat st;
    if (stat(s.settingsPath, &st) != 0) {
        if (!force) return;
        // a file to edit, with the defaults
        if (FILE* f = fopen(s.settingsPath, "w")) {
            fputs(kDefaultSettings, f);
            fclose(f);
            xrlog("settings: wrote the defaults to %s", s.settingsPath);
        }
        if (stat(s.settingsPath, &st) != 0) return;
    }
    if (!force && st.st_mtime == s.settingsTime) return;
    s.settingsTime = st.st_mtime;
    FILE* f = fopen(s.settingsPath, "r");
    if (!f) return;
    Settings next;
    char line[256];
    // 2.4.1: window_resolution over kWindowResolutionMax, or 0 (the headset's own), in the file (the last one counts)
    bool windowCapped = false;
    float windowAsked = 0.0f;
    while (fgets(line, sizeof line, f)) {
        char* eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char* key = line;
        char* v = eq + 1;
        while (*key == ' ' || *key == '\t') key++;
        for (char* c = eq - 1; c >= key && (*c == ' ' || *c == '\t'); c--) *c = 0;
        while (*v == ' ' || *v == '\t') v++;
        for (char* c = v + strlen(v) - 1; c >= v && (*c == '\n' || *c == '\r' || *c == ' ' || *c == '\t'); c--)
            *c = 0;
        if (!strcmp(key, "window_resolution")) {
            windowAsked = (float)atof(v);
            windowCapped = windowAsked > float(kWindowResolutionMax) || windowAsked <= 0.0f;
        }
        applySetting(next, key, v);
    }
    fclose(f);
    if (windowCapped)
        xrlog("settings: window_resolution %.0f%s, capped to %d", windowAsked,
              windowAsked <= 0.0f ? " (the headset's own)" : "", kWindowResolutionMax);
    const bool refreshChanged = activeRefresh(next) != activeRefresh(s.settings);  // (1.1.9: the mode's too)
    s.settings = next;
    {
        std::lock_guard lock{s_shared};
        s_sharedSettings = next;
    }
    if (refreshChanged && !force) s_refreshDirty = true;  // the mode or its Frecuencia changed: applied now
    // the screen's 3D; the diorama sets its own eye shift every frame (pc_vr_diorama.cpp)
    s_stereoApplied[0] = -1.0f;  // the screen's 3D applied again (updateScreenStereo)
    xrlog("settings: mode %s; table %.0fx%.0f cm, %.0f m of the game across, %.2f m away, %.2f m below the eyes, "
          "fade %.2f m, %s the camera",
          next.window ? "ventana" : next.diorama ? "maqueta" : "pantalla", next.tableWidth * 100.0f, next.tableDepth * 100.0f, next.tableSpan,
          next.tableDistance, next.tableHeight, next.tableFade, next.tableFollowYaw ? "turning with" : "not turning with");
    xrlog("settings: screen %.1f m wide, %.1f m away, %.1f m up, %.2f m right, %.0f deg, frame %s; passthrough %s; "
          "refresh %d Hz; 3D %s (strength %.3f, focus %.0f)",
          next.width, next.distance, next.height, next.screenX, next.screenYaw, next.screenFrame ? "on" : "off",
          next.passthrough ? "on" : "off", activeRefresh(next),
          next.stereo ? "on" : "off", next.stereoStrength, next.stereoFocus);
    xrlog("settings: resolution %d lines (3D %d, bubble %d, window %d), now %s; CPU low %s",
          next.resolution, resolutionOf(next, "stereo_resolution"), resolutionOf(next, "diorama_resolution"),
          resolutionOf(next, "window_resolution"),
          activeResolutionKey(next), next.cpuLow ? "on" : "off");
    xrlog("settings: window %.2f m wide, %.2f m away, %.2f m up, %.2f m right, %.0f deg; scale %.2f, camera %.2f m "
          "behind, coming out %s (%.2f m)",
          next.windowWidth, next.windowDistance, next.windowHeight, next.windowX, next.windowYaw, next.windowScale,
          next.windowDepth, next.windowPopoutOn ? "on" : "off", next.windowPopout);
}

// ---- Instance (on the game's thread, before Aurora) ----------------------------------------------

bool initInstance() {
    PFN_xrInitializeLoaderKHR initLoader = nullptr;
    if (!ok(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&initLoader),
            "xrGetInstanceProcAddr(xrInitializeLoaderKHR)") ||
        !initLoader)
        return false;
    JNIEnv* env = (JNIEnv*)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity) {
        xrlog("no Android activity");
        return false;
    }
    env->GetJavaVM(&s.vm);
    s.activity = env->NewGlobalRef(activity);
    env->DeleteLocalRef(activity);

    XrLoaderInitInfoAndroidKHR loaderInfo{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    loaderInfo.applicationVM = s.vm;
    loaderInfo.applicationContext = s.activity;
    if (!ok(initLoader((const XrLoaderInitInfoBaseHeaderKHR*)&loaderInfo), "xrInitializeLoaderKHR")) return false;

    uint32_t count = 0;
    if (!ok(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr),
            "xrEnumerateInstanceExtensionProperties"))
        return false;
    std::vector<XrExtensionProperties> exts(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, count, &count, exts.data());
    if (!hasExtension(exts, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME)) {
        xrlog("the runtime has no OpenGL ES support");
        return false;
    }
    std::vector<const char*> enable = {XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
                                       XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME};
    s.hasRefreshRate = hasExtension(exts, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    if (s.hasRefreshRate) enable.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    s.hasPassthrough = hasExtension(exts, XR_FB_PASSTHROUGH_EXTENSION_NAME);
    if (s.hasPassthrough) enable.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
    // the room the headset knows, for the open roof and the flowers (wq_sky.cpp)
    for (const char* name : {XR_FB_SPATIAL_ENTITY_EXTENSION_NAME, XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME,
                             XR_FB_SPATIAL_ENTITY_STORAGE_EXTENSION_NAME, XR_FB_SCENE_EXTENSION_NAME})
        if (hasExtension(exts, name)) {
            enable.push_back(name);
        } else {
            xrlog("room: the headset does not offer %s", name);
        }
    s.hasPerf = hasExtension(exts, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    if (s.hasPerf) enable.push_back(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    s.hasPerfMetrics = hasExtension(exts, XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
    if (s.hasPerfMetrics) enable.push_back(XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
    // the controllers' own profiles (1.1.1), asked for only when listed: Quest 3 and 3S's Touch Plus
    // (/interaction_profiles/meta/touch_controller_plus) and the Touch Pro
    s.hasTouchPlus = hasExtension(exts, XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME);
    if (s.hasTouchPlus) enable.push_back(XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME);
    s.hasTouchPro = hasExtension(exts, XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME);
    if (s.hasTouchPro) enable.push_back(XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME);

    XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android.applicationVM = s.vm;
    android.applicationActivity = s.activity;
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &android;
    strcpy(ci.applicationInfo.applicationName, "WakerQuest");
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "Aurora");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = uint32_t(enable.size());
    ci.enabledExtensionNames = enable.data();
    if (!ok(xrCreateInstance(&ci, &s.instance), "xrCreateInstance")) return false;

    XrSystemGetInfo sys{XR_TYPE_SYSTEM_GET_INFO};
    sys.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!ok(xrGetSystem(s.instance, &sys, &s.system), "xrGetSystem")) return false;
    XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
    xrGetSystemProperties(s.instance, s.system, &props);
    xrlog("instance: %s (refresh rate %s, passthrough %s, Touch Plus profile %s, Touch Pro profile %s)",
          props.systemName, s.hasRefreshRate ? "yes" : "no", s.hasPassthrough ? "yes" : "no",
          s.hasTouchPlus ? "yes" : "no", s.hasTouchPro ? "yes" : "no");
    return true;
}

// ---- EGL and GL (on the layer's thread) ----------------------------------------------------------

template <typename T>
bool proc(T& out, const char* name) {
    out = reinterpret_cast<T>(eglGetProcAddress(name));
    if (!out) xrlog("EGL/GL: no %s", name);
    return out != nullptr;
}

bool initEgl() {
    s.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (s.display == EGL_NO_DISPLAY || !eglInitialize(s.display, nullptr, nullptr)) {
        xrlog("EGL: no display");
        return false;
    }
    const EGLint configAttr[] = {EGL_RED_SIZE,     8, EGL_GREEN_SIZE,      8,
                                 EGL_BLUE_SIZE,    8, EGL_ALPHA_SIZE,      8,
                                 EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
                                 EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(s.display, configAttr, &s.config, 1, &n) || n < 1) {
        xrlog("EGL: no RGBA8 ES 3 config");
        return false;
    }
    // 1.1.1: a high priority when the driver offers it (EGL_IMG_context_priority, a hint), so the
    // layer's copies and panels are not queued behind a long Aurora frame on the GPU
    const char* eglExts = eglQueryString(s.display, EGL_EXTENSIONS);
    const bool priority = eglExts != nullptr && strstr(eglExts, "EGL_IMG_context_priority") != nullptr;
    const EGLint highAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_PRIORITY_LEVEL_IMG,
                               EGL_CONTEXT_PRIORITY_HIGH_IMG, EGL_NONE};
    const EGLint contextAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    s.context = priority ? eglCreateContext(s.display, s.config, EGL_NO_CONTEXT, highAttr) : EGL_NO_CONTEXT;
    if (s.context != EGL_NO_CONTEXT) {
        EGLint level = 0;
        eglQueryContext(s.display, s.context, EGL_CONTEXT_PRIORITY_LEVEL_IMG, &level);
        xrlog("EGL: context priority %s", level == EGL_CONTEXT_PRIORITY_HIGH_IMG ? "high" : "as the driver gives");
    } else {
        s.context = eglCreateContext(s.display, s.config, EGL_NO_CONTEXT, contextAttr);
    }
    const EGLint pbufferAttr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    s.pbuffer = eglCreatePbufferSurface(s.display, s.config, pbufferAttr);
    if (s.context == EGL_NO_CONTEXT || s.pbuffer == EGL_NO_SURFACE ||
        !eglMakeCurrent(s.display, s.pbuffer, s.pbuffer, s.context)) {
        xrlog("EGL: context failed (0x%x)", eglGetError());
        return false;
    }
    if (!proc(s.createImage, "eglCreateImageKHR") || !proc(s.destroyImage, "eglDestroyImageKHR") ||
        !proc(s.nativeClientBuffer, "eglGetNativeClientBufferANDROID") ||
        !proc(s.createSync, "eglCreateSyncKHR") || !proc(s.destroySync, "eglDestroySyncKHR") ||
        !proc(s.waitSync, "eglWaitSyncKHR") || !proc(s.clientWaitSync, "eglClientWaitSyncKHR") ||
        !proc(s.imageTargetTexture, "glEGLImageTargetTexture2DOES"))
        return false;
    xrlog("EGL: GLES context ready (%s)", (const char*)glGetString(GL_RENDERER));
    return true;
}

GLuint compile(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint okc = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &okc);
    if (!okc) {
        char log[1024] = "";
        glGetShaderInfoLog(sh, sizeof log, nullptr, log);
        xrlog("copy shader: %s", log);
    }
    return sh;
}

// The copy into the screen's swapchain. Aurora's buffer holds the game's sRGB-encoded colours with
// row 0 at the top; an sRGB swapchain encodes what is written, so they are decoded first, and GL's
// row 0 is the bottom of the image, so the picture is flipped.
bool initCopy() {
    static const char* vs = R"(#version 300 es
out vec2 v_uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_uv = vec2(p.x, 1.0 - p.y);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    static const char* fs = R"(#version 300 es
precision highp float;
uniform sampler2D u_tex;
uniform int u_linear;
uniform int u_alpha;  // the diorama: keep the alpha (straight in the buffer), premultiplied for OpenXR
                      // 2, 3: the room's ambience after one or two screen eyes (those stay opaque)
uniform vec2 u_flat;  // 1.1.8: the screen's 3D: x the width of one eye in the buffer (0: off), y the strip (of an eye)
uniform vec2 u_hud;   // with u_alpha 1: the HUD's part of the buffer (the window's ambience after it)
in vec2 v_uv;
out vec4 o_color;
void main() {
    vec4 t = texture(u_tex, v_uv);
    if (u_flat.x > 0.0 && v_uv.x < 2.0 * u_flat.x) {
        // the strips at the eyes' left and right edges: the left eye's picture in both (flat, on the screen)
        float right = step(u_flat.x, v_uv.x);
        float lx = (v_uv.x - right * u_flat.x) / u_flat.x;
        float k = 1.0 - smoothstep(0.0, u_flat.y, min(lx, 1.0 - lx));
        if (k > 0.0 && right > 0.5) t = mix(t, texture(u_tex, vec2(v_uv.x - u_flat.x, v_uv.y)), k);
    }
    vec3 c = t.rgb;
    if (u_linear != 0)
        c = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
    float a = t.a;
    // the HUD's third: over its transparent background, the game's 2D often leaves the alpha unwritten
    // (the dialogue box, its text): what has colour shows
    if (u_alpha >= 2 && v_uv.x < (u_alpha == 2 ? 0.3333 : 0.5)) a = 1.0;
    if (u_alpha == 1 && v_uv.x > u_hud.x && v_uv.x < u_hud.y) {
        // ... and the game paints a full-screen opaque black behind its 2D: pure black is the background
        float m = max(max(t.r, t.g), t.b);
        a = m < 0.02 ? 0.0 : max(a, smoothstep(0.02, 0.12, m));
    }
    o_color = u_alpha != 0 ? vec4(c * a, a) : vec4(c, 1.0);
}
)";
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    s.copyProg = glCreateProgram();
    glAttachShader(s.copyProg, v);
    glAttachShader(s.copyProg, f);
    glLinkProgram(s.copyProg);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint linked = 0;
    glGetProgramiv(s.copyProg, GL_LINK_STATUS, &linked);
    if (!linked) {
        xrlog("copy program did not link");
        return false;
    }
    glUseProgram(s.copyProg);
    glUniform1i(glGetUniformLocation(s.copyProg, "u_tex"), 0);
    s.copyULinear = glGetUniformLocation(s.copyProg, "u_linear");
    s.copyUAlpha = glGetUniformLocation(s.copyProg, "u_alpha");
    s.copyUHud = glGetUniformLocation(s.copyProg, "u_hud");
    s.copyUFlat = glGetUniformLocation(s.copyProg, "u_flat");
    return true;
}

// An Aurora buffer as a texture, imported once (Aurora's ring has three; a size change makes three
// more, and the oldest beyond six are dropped). Each entry holds a reference to its buffer.
GLuint textureFor(AHardwareBuffer* buffer) {
    for (const Cached& c : s.cache)
        if (c.buffer == buffer) return c.texture;
    Cached c;
    c.buffer = buffer;
    AHardwareBuffer_acquire(buffer);
    EGLClientBuffer client = s.nativeClientBuffer(buffer);
    const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    c.image = client ? s.createImage(s.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, attr)
                     : EGL_NO_IMAGE_KHR;
    if (c.image == EGL_NO_IMAGE_KHR) {
        xrlog("eglCreateImageKHR for an Aurora buffer failed (0x%x)", eglGetError());
        AHardwareBuffer_release(buffer);
        return 0;
    }
    glGenTextures(1, &c.texture);
    glBindTexture(GL_TEXTURE_2D, c.texture);
    s.imageTargetTexture(GL_TEXTURE_2D, (GLeglImageOES)c.image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    while (s.cache.size() >= 6) {
        Cached& old = s.cache.front();
        glDeleteTextures(1, &old.texture);
        s.destroyImage(s.display, old.image);
        AHardwareBuffer_release(old.buffer);
        s.cache.erase(s.cache.begin());
    }
    s.cache.push_back(c);
    xrlog("imported Aurora buffer %p as texture %u", (void*)buffer, c.texture);
    return c.texture;
}

// ---- Session -------------------------------------------------------------------------------------

// The GPU's load (wq_xr_gpu_busy, for the vegetation's adaptive distance): the runtime's device GPU
// utilization (XR_META_performance_metrics, turned on with the session), else the kernel's own counter
// (/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage, when the app may read it); polled every 250 ms on the
// XR thread. Neither: -1 (pc_veg_distance.cpp then goes by the frames lost alone).
void startGpuBusy() {
    if (!s.hasPerfMetrics) return;
    PFN_xrSetPerformanceMetricsStateMETA setState = nullptr;
    xrGetInstanceProcAddr(s.instance, "xrSetPerformanceMetricsStateMETA", (PFN_xrVoidFunction*)&setState);
    xrGetInstanceProcAddr(s.instance, "xrQueryPerformanceMetricsCounterMETA", (PFN_xrVoidFunction*)&s.queryCounter);
    XrPerformanceMetricsStateMETA state{XR_TYPE_PERFORMANCE_METRICS_STATE_META};
    state.enabled = XR_TRUE;
    if (!setState || !s.queryCounter || XR_FAILED(setState(s.session, &state)) ||
        XR_FAILED(xrStringToPath(s.instance, "/perfmetrics_meta/device/gpu_utilization", &s.gpuUtilPath))) {
        s.queryCounter = nullptr;
        xrlog("GPU load: the runtime's metrics are not available");
        return;
    }
    xrlog("GPU load: the runtime's metrics (device GPU utilization)");
}

float readKgslBusy() {
    if (s.kgslFd == -2) {
        s.kgslFd = open("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", O_RDONLY | O_CLOEXEC);
        xrlog("GPU load: kgsl's counter %s", s.kgslFd >= 0 ? "readable" : "not readable");
    }
    if (s.kgslFd < 0) return -1.0f;
    char buf[16];
    const ssize_t n = pread(s.kgslFd, buf, sizeof buf - 1, 0);
    if (n <= 0) return -1.0f;
    buf[n] = 0;
    return (float)atoi(buf);
}

void pollGpuBusy() {
    const uint64_t now = SDL_GetTicks();
    if (now - s.gpuPolledMs < 250) return;
    s.gpuPolledMs = now;
    float busy = -1.0f;
    if (s.queryCounter) {
        XrPerformanceMetricsCounterMETA c{XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
        if (XR_SUCCEEDED(s.queryCounter(s.session, s.gpuUtilPath, &c))) {
            if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_FLOAT_VALUE_VALID_BIT_META) busy = c.floatValue;
            else if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_UINT_VALUE_VALID_BIT_META) busy = (float)c.uintValue;
        }
    }
    if (busy >= 0.0f && s_gpuBusy.load(std::memory_order_relaxed) < 0.0f)
        xrlog("GPU load: first reading %.1f (the runtime's counter)", busy);
    if (busy < 0.0f) busy = readKgslBusy();
    s_gpuBusy.store(busy, std::memory_order_relaxed);
}

bool initSession() {
    PFN_xrGetOpenGLESGraphicsRequirementsKHR getReqs = nullptr;
    xrGetInstanceProcAddr(s.instance, "xrGetOpenGLESGraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getReqs);
    if (!getReqs) return false;
    XrGraphicsRequirementsOpenGLESKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    if (!ok(getReqs(s.instance, s.system, &reqs), "xrGetOpenGLESGraphicsRequirementsKHR")) return false;

    XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    binding.display = s.display;
    binding.config = s.config;
    binding.context = s.context;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = s.system;
    if (!ok(xrCreateSession(s.instance, &sci, &s.session), "xrCreateSession")) return false;

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    if (!ok(xrCreateReferenceSpace(s.session, &rs, &s.space), "xrCreateReferenceSpace")) return false;
    {
        XrReferenceSpaceCreateInfo st{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        st.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
        st.poseInReferenceSpace.orientation.w = 1.0f;
        if (XR_FAILED(xrCreateReferenceSpace(s.session, &st, &s.stageSpace))) s.stageSpace = XR_NULL_HANDLE;
    }

    uint32_t fmtCount = 0;
    xrEnumerateSwapchainFormats(s.session, 0, &fmtCount, nullptr);
    std::vector<int64_t> fmts(fmtCount);
    xrEnumerateSwapchainFormats(s.session, fmtCount, &fmtCount, fmts.data());
    for (int64_t f : fmts) s.srgb |= f == GL_SRGB8_ALPHA8;
    xrlog("session created (swapchain %s)", s.srgb ? "sRGB" : "RGBA8");
    startGpuBusy();
    return true;
}

// 1.1.8: a swapchain (and with it Aurora's buffer, which has its size) made anew costs a stall and memory churn;
// more than 6 in a minute is logged, once a minute, with the last size change.
void noteSwapchainRecreation(uint32_t w, uint32_t h) {
    static std::vector<uint64_t> times;
    static uint64_t lastWarnNs = 0;
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
    times.push_back(now);
    times.erase(std::remove_if(times.begin(), times.end(), [now](uint64_t t) { return now - t > 60000000000ull; }),
                times.end());
    if (times.size() > 6 && now - lastWarnNs >= 60000000000ull) {
        lastWarnNs = now;
        xrlog("warning: %zu swapchain/buffer recreations in the last minute (last: %ux%u before, %ux%u now)",
              times.size(), s.screenW, s.screenH, w, h);
    }
}

// The screen's swapchain, the size of Aurora's buffers.
bool ensureSwapchain(uint32_t w, uint32_t h) {
    if (s.swapchain && w == s.screenW && h == s.screenH) return true;
    if (s.swapchain) noteSwapchainRecreation(w, h);
    if (s.swapchain) {
        glDeleteFramebuffers(GLsizei(s.fbos.size()), s.fbos.data());
        xrDestroySwapchain(s.swapchain);
        s.swapchain = XR_NULL_HANDLE;
        s.haveScreen = false;
    }
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sc.format = s.srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    sc.sampleCount = 1;
    sc.width = w;
    sc.height = h;
    sc.faceCount = 1;
    sc.arraySize = 1;
    sc.mipCount = 1;
    if (!ok(xrCreateSwapchain(s.session, &sc, &s.swapchain), "xrCreateSwapchain")) return false;
    uint32_t n = 0;
    xrEnumerateSwapchainImages(s.swapchain, 0, &n, nullptr);
    s.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(s.swapchain, n, &n, (XrSwapchainImageBaseHeader*)s.images.data());
    s.fbos.assign(n, 0);
    glGenFramebuffers(GLsizei(n), s.fbos.data());
    for (uint32_t i = 0; i < n; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, s.fbos[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.images[i].image, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s.screenW = w;
    s.screenH = h;
    xrlog("screen swapchain %ux%u, %u images", w, h, n);
    return true;
}

XrAction makeAction(const char* name, XrActionType type, bool bothHands) {
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    strcpy(ci.actionName, name);
    strcpy(ci.localizedActionName, name);
    ci.actionType = type;
    if (bothHands) {
        ci.countSubactionPaths = 2;
        ci.subactionPaths = s.hands;
    }
    XrAction act = XR_NULL_HANDLE;
    ok(xrCreateAction(s.actionSet, &ci, &act), name);
    return act;
}

bool initActions() {
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(si.actionSetName, "gamecube");
    strcpy(si.localizedActionSetName, "GameCube controller");
    if (!ok(xrCreateActionSet(s.instance, &si, &s.actionSet), "xrCreateActionSet")) return false;
    s.hands[0] = toPath("/user/hand/left");
    s.hands[1] = toPath("/user/hand/right");
    s.move = makeAction("move", XR_ACTION_TYPE_VECTOR2F_INPUT, false);
    s.camera = makeAction("camera", XR_ACTION_TYPE_VECTOR2F_INPUT, false);
    s.a = makeAction("a", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    s.b = makeAction("b", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    s.x = makeAction("x", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    s.y = makeAction("y", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    s.gripR = makeAction("grip_r", XR_ACTION_TYPE_FLOAT_INPUT, false);
    s.l3Click = makeAction("menu_click", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    s.start = makeAction("start", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    s.trigL = makeAction("trigger_l", XR_ACTION_TYPE_FLOAT_INPUT, false);
    s.trigR = makeAction("trigger_r", XR_ACTION_TYPE_FLOAT_INPUT, false);
    s.rumble = makeAction("rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT, true);
    s.handPose = makeAction("hand_pose", XR_ACTION_TYPE_POSE_INPUT, false);
    s.aimPose = makeAction("aim_pose", XR_ACTION_TYPE_POSE_INPUT, true);
    s.stickClick = makeAction("stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
    s.gripL = makeAction("grip_l", XR_ACTION_TYPE_FLOAT_INPUT, false);
    s.handPoseL = makeAction("hand_pose_l", XR_ACTION_TYPE_POSE_INPUT, false);

    const struct {
        XrAction act;
        const char* path;
    } binds[] = {
        {s.move, "/user/hand/left/input/thumbstick"},
        {s.camera, "/user/hand/right/input/thumbstick"},
        {s.a, "/user/hand/right/input/a/click"},
        {s.b, "/user/hand/right/input/b/click"},
        {s.x, "/user/hand/left/input/x/click"},
        {s.y, "/user/hand/left/input/y/click"},
        {s.gripR, "/user/hand/right/input/squeeze/value"},
        {s.l3Click, "/user/hand/left/input/thumbstick/click"},
        {s.start, "/user/hand/left/input/menu/click"},
        {s.trigL, "/user/hand/left/input/trigger/value"},
        {s.trigR, "/user/hand/right/input/trigger/value"},
        {s.rumble, "/user/hand/left/output/haptic"},
        {s.rumble, "/user/hand/right/output/haptic"},
        {s.handPose, "/user/hand/right/input/grip/pose"},
        {s.aimPose, "/user/hand/left/input/aim/pose"},
        {s.aimPose, "/user/hand/right/input/aim/pose"},
        {s.stickClick, "/user/hand/right/input/thumbstick/click"},
        {s.gripL, "/user/hand/left/input/squeeze/value"},
        {s.handPoseL, "/user/hand/left/input/grip/pose"},
    };
    // The same bindings for each Touch profile the runtime may pick (1.1.1): the Quest 2's Touch,
    // Quest 3 and 3S's Touch Plus, the Touch Pro (the last two with their extensions); the simple
    // controller as a fallback (the triggers as select, the menu, the poses, the haptics). A profile
    // the runtime refuses is skipped; only none at all stops the controls.
    std::vector<XrActionSuggestedBinding> suggested;
    for (const auto& bnd : binds) suggested.push_back({bnd.act, toPath(bnd.path)});
    struct Profile {
        const char* path;
        bool use;
    };
    const Profile touchProfiles[] = {
        {"/interaction_profiles/oculus/touch_controller", true},
        {"/interaction_profiles/meta/touch_controller_plus", s.hasTouchPlus},
        {"/interaction_profiles/facebook/touch_controller_pro", s.hasTouchPro},
    };
    int profiles = 0;
    for (const Profile& pr : touchProfiles) {
        if (!pr.use) continue;
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = toPath(pr.path);
        sb.countSuggestedBindings = uint32_t(suggested.size());
        sb.suggestedBindings = suggested.data();
        const XrResult r = xrSuggestInteractionProfileBindings(s.instance, &sb);
        if (XR_SUCCEEDED(r)) profiles++;
        else xrlog("bindings for %s refused (%d); skipped", pr.path, int(r));
    }
    {
        // the simple controller: the triggers' click as the game's A (right) and the L trigger (left),
        // the menu as START, the poses and the haptics
        const struct {
            XrAction act;
            const char* path;
        } simple[] = {
            {s.a, "/user/hand/right/input/select/click"},
            {s.start, "/user/hand/left/input/menu/click"},
            {s.rumble, "/user/hand/left/output/haptic"},
            {s.rumble, "/user/hand/right/output/haptic"},
            {s.handPose, "/user/hand/right/input/grip/pose"},
            {s.handPoseL, "/user/hand/left/input/grip/pose"},
            {s.aimPose, "/user/hand/left/input/aim/pose"},
            {s.aimPose, "/user/hand/right/input/aim/pose"},
        };
        std::vector<XrActionSuggestedBinding> sv;
        for (const auto& bnd : simple) sv.push_back({bnd.act, toPath(bnd.path)});
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = toPath("/interaction_profiles/khr/simple_controller");
        sb.countSuggestedBindings = uint32_t(sv.size());
        sb.suggestedBindings = sv.data();
        const XrResult r = xrSuggestInteractionProfileBindings(s.instance, &sb);
        if (XR_SUCCEEDED(r)) profiles++;
        else xrlog("bindings for /interaction_profiles/khr/simple_controller refused (%d); skipped", int(r));
    }
    if (profiles == 0) {
        xrlog("no controller profile accepted");
        return false;
    }
    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &s.actionSet;
    if (!ok(xrAttachSessionActionSets(s.session, &ai), "xrAttachSessionActionSets")) return false;
    XrActionSpaceCreateInfo asi{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    asi.action = s.handPose;
    asi.poseInActionSpace.orientation.w = 1.0f;
    ok(xrCreateActionSpace(s.session, &asi, &s.handSpace), "xrCreateActionSpace");
    asi.action = s.handPoseL;
    ok(xrCreateActionSpace(s.session, &asi, &s.handSpaceL), "xrCreateActionSpace (left grip)");
    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo aim{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        aim.action = s.aimPose;
        aim.subactionPath = s.hands[h];
        aim.poseInActionSpace.orientation.w = 1.0f;
        ok(xrCreateActionSpace(s.session, &aim, &s.aimSpace[h]), "xrCreateActionSpace (aim)");
    }
    xrlog("Touch controller bindings ready (%d profiles)", profiles);
    return true;
}

void setRefreshRate() {
    const int hz = activeRefresh(s.settings);  // the mode's (1.1.9)
    s.refreshAsked = hz;
    if (!s.hasRefreshRate || hz <= 0) return;
    PFN_xrEnumerateDisplayRefreshRatesFB enumerate = nullptr;
    PFN_xrRequestDisplayRefreshRateFB request = nullptr;
    xrGetInstanceProcAddr(s.instance, "xrEnumerateDisplayRefreshRatesFB", (PFN_xrVoidFunction*)&enumerate);
    xrGetInstanceProcAddr(s.instance, "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction*)&request);
    if (!enumerate || !request) return;
    uint32_t n = 0;
    if (XR_FAILED(enumerate(s.session, 0, &n, nullptr)) || !n) return;
    std::vector<float> rates(n);
    enumerate(s.session, n, &n, rates.data());
    float best = 0.0f, lowest = rates[0];
    for (float r : rates) {
        lowest = r < lowest ? r : lowest;
        if (r <= float(hz) + 0.5f && r > best) best = r;
    }
    if (best <= 0.0f) best = lowest;
    if (ok(request(s.session, best), "xrRequestDisplayRefreshRateFB")) xrlog("refresh rate %.0f Hz", best);
}

// The GPU's clock: its sustained low level, cooler (1.1.9: no more gpu_boost; the game is GPU-bound in the
// diorama: both eyes and the HUD each frame). The CPU's (cpu_low, Ahorro) only when
// asked: its sustained low level; back to the sustained high one when turned off again.
// cpuSet false: the CPU left as it is. Applied when they change.
void setPerfLevel(XrPerfSettingsLevelEXT gpu, XrPerfSettingsLevelEXT cpu, bool cpuSet = true) {
    PFN_xrPerfSettingsSetPerformanceLevelEXT setLevel = nullptr;
    xrGetInstanceProcAddr(s.instance, "xrPerfSettingsSetPerformanceLevelEXT", (PFN_xrVoidFunction*)&setLevel);
    if (!setLevel) return;
    auto name = [](XrPerfSettingsLevelEXT l) {
        return l == XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT ? "sustained high" : "sustained low";
    };
    if (ok(setLevel(s.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, gpu), "xrPerfSettingsSetPerformanceLevelEXT (GPU)"))
        xrlog("GPU level: %s", name(gpu));
    if (cpuSet && ok(setLevel(s.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, cpu), "xrPerfSettingsSetPerformanceLevelEXT (CPU)"))
        xrlog("CPU level: %s", name(cpu));
}

void updatePerformance() {
    const int want = s.settings.cpuLow ? 2 : 0;
    if (!s.hasPerf || want == s.perfApplied) return;
    // the CPU only once cpu_low has been on (never set otherwise)
    const bool cpuSet = (want & 2) != 0 || (s.perfApplied >= 0 && (s.perfApplied & 2) != 0);
    s.perfApplied = want;
    setPerfLevel(XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT,
                 (want & 2) ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT : XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT, cpuSet);
}

// The runtime warns that the headset is getting hot (XR_EXT_performance_settings): both clocks down to
// their sustained low level (the CPU whatever cpu_low says, until it is changed again).
void onPerfNotification(const XrEventDataPerfSettingsEXT& e) {
    const char* domain = e.domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT ? "GPU" : "CPU";
    const char* sub = e.subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_COMPOSITING_EXT ? "compositing"
                      : e.subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_RENDERING_EXT ? "rendering"
                                                                                 : "thermal";
    auto level = [](XrPerfSettingsNotificationLevelEXT l) {
        return l == XR_PERF_SETTINGS_NOTIF_LEVEL_NORMAL_EXT    ? "normal"
               : l == XR_PERF_SETTINGS_NOTIF_LEVEL_WARNING_EXT ? "warning"
                                                               : "impaired";
    };
    xrlog("performance notification: %s %s %s -> %s", domain, sub, level(e.fromLevel), level(e.toLevel));
    if (e.subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_THERMAL_EXT && s.hasPerf &&
        (e.toLevel == XR_PERF_SETTINGS_NOTIF_LEVEL_WARNING_EXT || e.toLevel == XR_PERF_SETTINGS_NOTIF_LEVEL_IMPAIRED_EXT)) {
        xrlog("the headset is hot: the CPU and the GPU down to sustained low");
        setPerfLevel(XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT);
    }
}

// The room as the bottom layer, started and paused as the setting changes. True while it shows.
bool updatePassthrough() {
    // the immersive mode covers the room whole: none, but in a special scene through its window
    // 1.6: the setting rules every other mode too (General tab): before, the diorama, the window and the open
    // roof always showed the room. The diorama obeys it as well: off, the bubble floats in black (its fade
    // and its birds still look right over black); a special scene still opens onto the room.
    const bool want = (!s.settings.immersive || s_special.load()) && (s.settings.passthrough || s_special.load()) &&
                      s.hasPassthrough;
    if (want == s.passthroughRunning) return want;
    if (want && !s.passthrough) {
        PFN_xrCreatePassthroughFB create = nullptr;
        PFN_xrCreatePassthroughLayerFB createLayer = nullptr;
        xrGetInstanceProcAddr(s.instance, "xrCreatePassthroughFB", (PFN_xrVoidFunction*)&create);
        xrGetInstanceProcAddr(s.instance, "xrCreatePassthroughLayerFB", (PFN_xrVoidFunction*)&createLayer);
        XrPassthroughCreateInfoFB pci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
        pci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
        if (!create || !createLayer || !ok(create(s.session, &pci, &s.passthrough), "xrCreatePassthroughFB")) {
            s.hasPassthrough = false;
            return false;
        }
        XrPassthroughLayerCreateInfoFB lci{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
        lci.passthrough = s.passthrough;
        lci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
        lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
        if (!ok(createLayer(s.session, &lci, &s.passthroughLayer), "xrCreatePassthroughLayerFB")) {
            s.hasPassthrough = false;
            return false;
        }
        s.passthroughRunning = true;
        xrlog("passthrough on");
        return true;
    }
    PFN_xrPassthroughStartFB start = nullptr;
    PFN_xrPassthroughPauseFB pause = nullptr;
    PFN_xrPassthroughLayerResumeFB resumeLayer = nullptr;
    PFN_xrPassthroughLayerPauseFB pauseLayer = nullptr;
    xrGetInstanceProcAddr(s.instance, "xrPassthroughStartFB", (PFN_xrVoidFunction*)&start);
    xrGetInstanceProcAddr(s.instance, "xrPassthroughPauseFB", (PFN_xrVoidFunction*)&pause);
    xrGetInstanceProcAddr(s.instance, "xrPassthroughLayerResumeFB", (PFN_xrVoidFunction*)&resumeLayer);
    xrGetInstanceProcAddr(s.instance, "xrPassthroughLayerPauseFB", (PFN_xrVoidFunction*)&pauseLayer);
    if (!start || !pause || !resumeLayer || !pauseLayer) return false;
    if (want) {
        start(s.passthrough);
        resumeLayer(s.passthroughLayer);
    } else {
        pauseLayer(s.passthroughLayer);
        pause(s.passthrough);
    }
    s.passthroughRunning = want;
    xrlog("passthrough %s", want ? "on" : "off");
    return want;
}

// The profile the runtime chose for each hand (after XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED):
// which controllers it sees, or none (hands, or the controllers asleep).
void logInteractionProfiles() {
    for (int h = 0; h < 2; h++) {
        XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
        char name[XR_MAX_PATH_LENGTH] = "none";
        if (XR_SUCCEEDED(xrGetCurrentInteractionProfile(s.session, s.hands[h], &st)) &&
            st.interactionProfile != XR_NULL_PATH) {
            uint32_t n = 0;
            if (XR_FAILED(xrPathToString(s.instance, st.interactionProfile, sizeof name, &n, name))) strcpy(name, "?");
        }
        xrlog("controller profile, %s hand: %s", h == 0 ? "left" : "right", name);
    }
}

void pollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(s.instance, &ev) == XR_SUCCESS) {
        wqs::sceneEvent(s.session, ev);
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto& sc = *reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
            s.state = sc.state;
            xrlog("session state %d", int(sc.state));
            switch (sc.state) {
            case XR_SESSION_STATE_READY: {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                s.running = ok(xrBeginSession(s.session, &bi), "xrBeginSession");
                if (s.running) {
                    setRefreshRate();
                    aurora_xr_present_enable(true);
                    {
                        std::lock_guard lock{s_shared};
                        s_sharedRunning = true;
                    }
                    xrlog("session running; Aurora presents to the headset (device support %s)",
                          aurora_xr_present_supported() ? "yes" : "not yet known or no");
                    if (s_paused.exchange(false)) {
                        COSAISetPaused(false);  // (the game thread's headsetPause does the same as it resumes)
                        xrlog("session running again: resumed");
                    }
                    // 1.5: the first time, the panel's combination on the size label for 5 s
                    static bool hinted = false;
                    if (!hinted) {
                        hinted = true;
                        s.labelWhat = 9;
                        s.sizeShownUntil = SDL_GetTicks() + 5000;
                    }
                } else if (s_paused.exchange(false)) {
                    // 1.5: no session to go back to: the game goes on rather than wait for ever
                    COSAISetPaused(false);
                    xrlog("session could not begin again: the game no longer paused");
                }
                break;
            }
            case XR_SESSION_STATE_STOPPING:
                // 1.5: the session stops without the app ending: the headset taken off (its proximity
                // sensor, then its sleep), or a system dialog over it (the USE_SCENE permission's). Up
                // to 1.4 the game ended here, the progress since the last save lost. Now it waits: no
                // frames to the headset, the game and its sound held (wq_xr_paused, pc_frame.cpp), until
                // the runtime makes the session READY again (the headset put on) and it begins anew. The
                // app closed from the headset's menu goes on to EXITING (below), or the activity ends
                // (SDL's quit: pc_frame.cpp's AURORA_EXIT), and that still ends the game.
                aurora_xr_present_enable(false);
                xrEndSession(s.session);
                s.running = false;
                {
                    std::lock_guard lock{s_shared};
                    s_sharedRunning = false;
                }
                s_paused.store(true);
                // 2.0: the sound held from here, not only once the game thread reaches its pause (headsetPause):
                // a game frame waiting on the window that cannot present no longer keeps it playing
                COSAISetPaused(true);
                xrlog("session stopping: paused");
                break;
            case XR_SESSION_STATE_EXITING:
            case XR_SESSION_STATE_LOSS_PENDING:
                // The player closed the app or left it from the headset's menu (the Meta button's
                // menu alone only makes the session VISIBLE). The game would go on in the background,
                // music and all, and there is no window to come back to: it ends here, as on a quit.
                // Saves are written when the game saves; the next start is fresh.
                aurora_xr_present_enable(false);
                s.running = false;
                s.exiting = true;
                xrlog("session %s: the game ends", sc.state == XR_SESSION_STATE_EXITING ? "exiting" : "lost");
                quitGuard();
                pc_exit(0);
            default:
                break;
            }
            s.focused = sc.state == XR_SESSION_STATE_FOCUSED;
            s_focusedShared.store(s.focused);
        } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
            logInteractionProfiles();
        } else if (ev.type == XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT) {
            onPerfNotification(*reinterpret_cast<XrEventDataPerfSettingsEXT*>(&ev));
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            aurora_xr_present_enable(false);
            s.running = false;
            s.exiting = true;
            xrlog("instance loss pending: the game ends");
            quitGuard();
            pc_exit(0);
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// ---- Controllers ---------------------------------------------------------------------------------

bool SDLCALL padRumble(void*, Uint16 low, Uint16 high) {
    s_rumbleWanted.store(low > high ? low : high);
    return true;
}

// The virtual gamepad, once SDL's joystick subsystem is up (Aurora initializes it). Buttons and
// axes in SDL's gamepad order, so SDL maps them as a standard gamepad.
void attachPad() {
    if (s.pad || !SDL_WasInit(SDL_INIT_JOYSTICK)) return;
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
    desc.name = "Quest Touch (WakerQuest)";
    desc.Rumble = padRumble;
    s.padId = SDL_AttachVirtualJoystick(&desc);
    if (!s.padId) {
        xrlog("SDL_AttachVirtualJoystick failed: %s", SDL_GetError());
        return;
    }
    s.pad = SDL_OpenJoystick(s.padId);
    if (!s.pad) {
        xrlog("SDL_OpenJoystick (virtual) failed: %s", SDL_GetError());
        return;
    }
    // the triggers rest at the axis minimum
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    xrlog("virtual gamepad attached (instance %u)", unsigned(s.padId));
}

bool getBool(XrAction act) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
    return XR_SUCCEEDED(xrGetActionStateBoolean(s.session, &gi, &st)) && st.isActive && st.currentState;
}
float getFloat(XrAction act) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
    return XR_SUCCEEDED(xrGetActionStateFloat(s.session, &gi, &st)) && st.isActive ? st.currentState : 0.0f;
}
XrVector2f getVec2(XrAction act) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
    if (XR_SUCCEEDED(xrGetActionStateVector2f(s.session, &gi, &st)) && st.isActive) return st.currentState;
    return {0.0f, 0.0f};
}
Sint16 stickAxis(float v) { return Sint16(clampf(v, -1.0f, 1.0f) * 32767.0f); }
Sint16 triggerAxis(float v) { return Sint16(-32768 + int(clampf(v, 0.0f, 1.0f) * 65535.0f)); }

void publishSettings() {
    std::lock_guard lock{s_shared};
    s_sharedSettings = s.settings;
}

void updateGrips(float gripL, float gripR, bool click, XrVector2f* stick, XrVector2f* moveStick);
void togglePanel();
void updatePanelGrab(float gripL, float gripR);
void pointerHaptic(int hand, float amplitude);
void updateEyeSwitch(float* r);  // 1.6: the eye switch (below)
void updateUpdateCard(float* r);  // 2.56: the update card (below)

void updatePad() {
    attachPad();
    if (!s.pad) return;
    XrVector2f m{0, 0}, c{0, 0};
    float l = 0, r = 0, z = 0;
    bool a = false, b = false, x = false, y = false, start = false;
    if (s.focused) {
        XrActiveActionSet active{s.actionSet, XR_NULL_PATH};
        XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
        si.countActiveActionSets = 1;
        si.activeActionSets = &active;
        if (XR_SUCCEEDED(xrSyncActions(s.session, &si))) {
            m = getVec2(s.move);
            c = getVec2(s.camera);
            l = getFloat(s.trigL);
            r = getFloat(s.trigR);
            a = getBool(s.a);
            b = getBool(s.b);
            x = getBool(s.x);
            y = getBool(s.y);
            start = getBool(s.start);
            timespec ts{};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            const uint64_t now = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
            {
                // the menu button (START): the runtime may show its press for a single frame of the
                // headset's (72-120 Hz), which the game, reading the pad at 30 fps, mostly missed (the
                // title, the intro): each press held at least kStartHoldNs
                constexpr uint64_t kStartHoldNs = 150000000ull;
                static uint64_t startUntil = 0;
                if (start) startUntil = now + kStartHoldNs;
                start = start || now < startUntil;
            }
            s.trig[0] = l;
            s.trig[1] = r;
            const float gripL = getFloat(s.gripL), gripR = getFloat(s.gripR);
            const bool stickClick = getBool(s.stickClick);
            const bool menu = s_menuOpen.load();
            // the left stick's click (L3): the GC's D-pad up, the map and the sea chart (1.1.9)
            const bool l3 = getBool(s.l3Click);
            if (l3 && !s.l3Was) {
                s.dpadUntil[0] = now + kDpadLeastNs;
                xrlog("L3: the D-pad up");
            }
            s.l3Was = l3;
            s.dpad[0] = l3;
            // the left grip + Y (1.1.9): the settings panel opened or closed; with the game's options menu
            // open, that menu closed instead (its own L+R+Z, held kMenuCloseNs or until it closes). Opening
            // while the grips run, updateGrips sees the press: what that grip took goes back, and it asks
            constexpr uint64_t kMenuCloseNs = 300000000ull;
            const bool gripY = y && gripL > 0.35f;
            const bool specialModel = s.settings.diorama && !s.settings.window && s_special.load() && !s_introFlat.load();
            if (gripY && !s.gripYWas) {
                if (menu) {
                    s.menuCloseUntil = now + kMenuCloseNs;
                    xrlog("left grip + Y: closing the game's options menu");
                } else if (wqp::isOpen() || s.comboHeld || specialModel) {
                    togglePanel();
                }
            }
            s.gripYWas = gripY;
            static bool panelWas = false, menuWas = false;
            const bool panel = wqp::isOpen();
            // the panel or the game's menu closing: until every trigger, grip and face button is let go,
            // not the game's (the B or the trigger that closed it)
            if ((panelWas && !panel) || (menuWas && !menu)) s.comboHeld = true;
            if (s.comboHeld && l < 0.2f && r < 0.2f && gripL < 0.2f && gripR < 0.2f && !a && !b && !x && !y)
                s.comboHeld = false;
            panelWas = panel;
            menuWas = menu;
            if (!menu) s.menuCloseUntil = 0;
            // the right stick's click alone (no grip held) is the game's Z; with a grip it puts what is
            // held back in its place (updateGrips)
            const bool gripping = gripL > 0.6f || gripR > 0.6f || s.gripDown[0] || s.gripDown[1];
            if (stickClick && !s.r3Was) s.r3Z = !gripping;
            if (!stickClick) s.r3Z = false;
            s.r3Was = stickClick;
            z = s.r3Z ? 1.0f : 0.0f;
            if (panel) {
                bool tick = false;
                wqp::nav(m.x, m.y, c.x, a, b, &tick);
                if (tick) pointerHaptic(s.activeHand, 0.15f);
                // a grip takes the panel
                updatePanelGrab(gripL, gripR);
            } else {
                s.panelGrabHand = -1;
                s.panelGrip[0] = s.panelGrip[1] = false;
            }
            if (panel || s.comboHeld) {
                m = c = {0.0f, 0.0f};
                l = r = z = 0.0f;
                a = b = x = y = start = false;
            } else if (menu) {
                // the options menu: the triggers are the laser pointer's clicks, not L and R; left grip + Y
                // closes it (that Y is not the menu's)
                l = r = 0.0f;
                z = 0.0f;
                if (gripL > 0.35f) y = false;
                if (now < s.menuCloseUntil) l = r = z = 1.0f;
            } else if (!(s.settings.diorama && !s.settings.window && s_special.load() && !s_introFlat.load())) {
                // every mode: the grips hold what they are on, and with one held the right stick scales
                // the world (not the C-stick meanwhile). Not the model while a special scene shows the
                // window instead
                s.face[0] = a, s.face[1] = b, s.face[2] = x, s.face[3] = y;
                updateGrips(gripL, gripR, stickClick, &c, &m);
                if (s.panelAsked) togglePanel();
                s.panelAsked = false;
                // the face buttons of a hand whose grip is held (1.1.6: the D-pad's, or ignored while it
                // holds something) are not the game's, until let go
                {
                    bool* btn[4] = {&a, &b, &x, &y};
                    // (from 0.35: below the grab's 0.6, so a half-pressed grip never lets them through)
                    const bool gripHeld[2] = {gripL > 0.35f || s.gripDown[0] || s.gripCombo[0],
                                              gripR > 0.35f || s.gripDown[1] || s.gripCombo[1]};
                    for (int i = 0; i < 4; i++) {
                        const int hand = i < 2 ? 1 : 0;  // A, B the right controller's; X, Y the left's
                        if (*btn[i] && gripHeld[hand]) s.faceHold[i] = true;
                        if (!*btn[i]) s.faceHold[i] = false;
                        if (s.faceHold[i]) *btn[i] = false;
                    }
                }
                // the trigger that holds the window's HUD (with its grip) is not the game's, until it is let
                // go (no L or R, nor a click when it is), 1.1.4
                for (int h = 0; h < 2; h++) {
                    float& t = h == 0 ? l : r;
                    if (s.whTrigHold[h] && !(s.grabbed[h] && s.grabWindow[h]) && t < 0.2f) s.whTrigHold[h] = false;
                    if (s.whTrigHold[h]) t = 0.0f;
                }
                // 1.6: the right trigger on the eye switch over the screen or the window: not the game's either
                updateEyeSwitch(&r);
                updateUpdateCard(&r);
            }
            // (1.1.6) the grips not run (the settings panel, the game's menu, a special scene over the
            // model, the controller just given back): no D-pad left pressed
            if (panel || s.comboHeld || menu || (s.settings.diorama && !s.settings.window && s_special.load() &&
                                                 !s_introFlat.load())) {
                for (int i = 0; i < 4; i++) s.dpad[i] = false, s.dpadUntil[i] = 0;
            }
        }
    }
    // The diorama, controls relative to the view: the left stick turned from the player's heading on the
    // model to the game camera's, so pushing it forward takes Link away from the player whichever way
    // the model or the camera has turned. The player's heading: from the head to the model's middle
    // (the head's own forward when it is nearly above it), smoothed.
    if (s.settings.diorama && s.settings.viewRelative && s_camHeadingValid.load() && s_rotateStick.load() &&
        !s_menuOpen.load()) {
        WqXrHead head{};
        {
            std::lock_guard lock{s_shared};
            head = s_heads[(s_nextTag - 1) % kHeadHistory].head;
        }
        if (head.tag != 0) {
            float vx = s.settings.tableX - head.pos[0], vz = -s.settings.tableDistance - head.pos[2];
            if (vx * vx + vz * vz < 0.3f * 0.3f) {
                const float x = head.rot[0], y = head.rot[1], z = head.rot[2], w = head.rot[3];
                vx = -2.0f * (x * z + w * y);
                vz = -(1.0f - 2.0f * (x * x + y * y));
            }
            const float viewHeading = std::atan2(vx, -vz);
            if (!s_viewHeadingValid) {
                s_viewHeading = viewHeading;
                s_viewHeadingValid = true;
            }
            float d = viewHeading - s_viewHeading;
            while (d > 3.14159265f) d -= 6.28318531f;
            while (d < -3.14159265f) d += 6.28318531f;
            s_viewHeading += 0.1f * d;
            const float delta = s_viewHeading - s_camHeading.load();
            const float cs = std::cos(delta), sn = std::sin(delta);
            const XrVector2f turned{m.x * cs + m.y * sn, -m.x * sn + m.y * cs};
            m = turned;
        }
    }
    // 2.5: aiming in the window, the laser at its edges turns the camera (the aim's stick: right turns right; the game's
    // aim looks down with the stick up, so up at the top edge is the stick down)
    {
        const float tx = s_aimTurnX.load(), ty = s_aimTurnY.load();
        if (tx != 0.0f || ty != 0.0f) {
            m.x = clampf(m.x + tx, -1.0f, 1.0f);
            m.y = clampf(s_aimInvert.load() ? m.y + ty : m.y - ty, -1.0f, 1.0f);
        }
    }
    // SDL's Y axes point down, OpenXR's up
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_LEFTX, stickAxis(m.x));
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_LEFTY, stickAxis(-m.y));
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_RIGHTX, stickAxis(c.x));
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_RIGHTY, stickAxis(-c.y));
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, triggerAxis(l));
    SDL_SetJoystickVirtualAxis(s.pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, triggerAxis(r));
    SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_SOUTH, a);
    SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_EAST, b);
    SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_WEST, x);
    SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_NORTH, y);
    SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, z > 0.6f);
    SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_START, start);
    // the GC's D-pad (grip + a face button, updateGrips; 1.1.6): none while the session is not focused,
    // the settings panel or the game's menu open
    {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t now = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
        const bool off = !s.focused || wqp::isOpen() || s_menuOpen.load();
        bool d[4];
        for (int i = 0; i < 4; i++) {
            d[i] = !off && (s.dpad[i] || now < s.dpadUntil[i]);
            if (off) s.dpad[i] = false, s.dpadUntil[i] = 0;
        }
        SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_DPAD_UP, d[0]);
        SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN, d[1]);
        SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT, d[2]);
        SDL_SetJoystickVirtualButton(s.pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, d[3]);
    }
}

void updateRumble() {
    const int want = s.running ? s_rumbleWanted.load() : 0;
    if (want == s.rumbleNow) return;
    s.rumbleNow = want;
    for (XrPath hand : s.hands) {
        XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
        hi.action = s.rumble;
        hi.subactionPath = hand;
        if (want <= 0) {
            xrStopHapticFeedback(s.session, &hi);
            continue;
        }
        XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
        v.amplitude = float(want) / 65535.0f;
        v.duration = 5000000000LL;  // 5 s; SDL stops it (Rumble with 0) when Aurora's duration ends
        v.frequency = XR_FREQUENCY_UNSPECIFIED;
        xrApplyHapticFeedback(s.session, &hi, (const XrHapticBaseHeader*)&v);
    }
}

// ---- The options menu's laser pointer ---------------------------------------------------------------

XrVector3f vadd(XrVector3f a, XrVector3f b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f vsub(XrVector3f a, XrVector3f b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrVector3f vscale(XrVector3f a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float vdot(XrVector3f a, XrVector3f b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
XrVector3f vcross(XrVector3f a, XrVector3f b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
XrVector3f vnorm(XrVector3f a) {
    const float l = std::sqrt(vdot(a, a));
    return l > 1e-6f ? vscale(a, 1.0f / l) : XrVector3f{0, 0, -1};
}
XrVector3f qrot(const XrQuaternionf& q, XrVector3f v) {
    const XrVector3f u{q.x, q.y, q.z};
    const XrVector3f t = vscale(vcross(u, v), 2.0f);
    return vadd(vadd(v, vscale(t, q.w)), vcross(u, t));
}
// a quaternion from orthonormal axes (the columns of a rotation)
XrQuaternionf qfromAxes(XrVector3f x, XrVector3f y, XrVector3f z) {
    XrQuaternionf q;
    const float tr = x.x + y.y + z.z;
    if (tr > 0.0f) {
        const float s4 = std::sqrt(tr + 1.0f) * 2.0f;
        q = {(y.z - z.y) / s4, (z.x - x.z) / s4, (x.y - y.x) / s4, 0.25f * s4};
    } else if (x.x > y.y && x.x > z.z) {
        const float s4 = std::sqrt(1.0f + x.x - y.y - z.z) * 2.0f;
        q = {0.25f * s4, (y.x + x.y) / s4, (z.x + x.z) / s4, (y.z - z.y) / s4};
    } else if (y.y > z.z) {
        const float s4 = std::sqrt(1.0f + y.y - x.x - z.z) * 2.0f;
        q = {(y.x + x.y) / s4, 0.25f * s4, (z.y + y.z) / s4, (z.x - x.z) / s4};
    } else {
        const float s4 = std::sqrt(1.0f + z.z - x.x - y.y) * 2.0f;
        q = {(z.x + x.z) / s4, (z.y + y.z) / s4, 0.25f * s4, (x.y - y.x) / s4};
    }
    return q;
}

// A static swapchain drawn once: the cursor (a soft white disc) or the ray (white, fading along it).
XrSwapchain makePointerTexture(uint32_t w, uint32_t h, int mode) {
    static GLuint prog = 0;
    static GLint uMode = -1;
    if (!prog) {
        static const char* vs = R"(#version 300 es
out vec2 v_uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
        static const char* fs = R"(#version 300 es
precision highp float;
uniform int u_mode;
in vec2 v_uv;
out vec4 o_color;
void main() {
    float a;
    if (u_mode == 2) {
        // the laser's red dot: a solid middle and a soft glow, premultiplied
        float r = length(v_uv - 0.5) * 2.0;
        float core = 1.0 - smoothstep(0.35, 0.5, r);
        float glow = (1.0 - smoothstep(0.4, 1.0, r)) * 0.5;
        a = max(core, glow);
        o_color = vec4(a, a * 0.08, a * 0.05, a);
        return;
    }
    if (u_mode == 0) {
        float r = length(v_uv - 0.5) * 2.0;
        a = 1.0 - smoothstep(0.75, 1.0, r);
    } else {
        float across = 1.0 - smoothstep(0.3, 1.0, abs(v_uv.y - 0.5) * 2.0);
        a = across * (1.0 - v_uv.x) * 0.8;
    }
    o_color = vec4(a, a, a, a);  // premultiplied white
}
)";
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
        prog = glCreateProgram();
        glAttachShader(prog, v);
        glAttachShader(prog, f);
        glLinkProgram(prog);
        glDeleteShader(v);
        glDeleteShader(f);
        uMode = glGetUniformLocation(prog, "u_mode");
    }
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = s.srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    sc.sampleCount = 1;
    sc.width = w;
    sc.height = h;
    sc.faceCount = 1;
    sc.arraySize = 1;
    sc.mipCount = 1;
    XrSwapchain chain = XR_NULL_HANDLE;
    if (!ok(xrCreateSwapchain(s.session, &sc, &chain), "xrCreateSwapchain (pointer)")) return XR_NULL_HANDLE;
    uint32_t n = 0;
    xrEnumerateSwapchainImages(chain, 0, &n, nullptr);
    std::vector<XrSwapchainImageOpenGLESKHR> images(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(chain, n, &n, (XrSwapchainImageBaseHeader*)images.data());
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrAcquireSwapchainImage(chain, &acq, &idx)) && XR_SUCCEEDED(xrWaitSwapchainImage(chain, &wait))) {
        GLuint fbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, images[idx].image, 0);
        glViewport(0, 0, GLsizei(w), GLsizei(h));
        glDisable(GL_BLEND);
        glUseProgram(prog);
        glUniform1i(uMode, mode);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(chain, &rel);
    }
    return chain;
}

// The frame around the giant screen and the window: a band of green leather with gold studs, drawn once
// by a shader into a static swapchain (our own procedural art: a pebbled grain, a rounded cel-shaded
// profile, a stitched seam along each edge and round brass-gold studs; nothing taken from the game).
// kFrameTexW x kFrameTexH, as long as 54 thicknesses (a 16:9 frame's top bar is 52): the frame's four bars
// show the part of it as long as each bar, so the leather keeps one scale (the studs stay round). y = 1 is the outer edge, y = 0 the edge against the
// picture. Opaque, so the compositor need not blend it.
constexpr uint32_t kFrameTexW = 3456, kFrameTexH = 64;
XrSwapchain makeFrameTexture() {
    static const char* vs = R"(#version 300 es
out vec2 v_px;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_px = p * vec2(3456.0, 64.0);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    static const char* fs = R"(#version 300 es
precision highp float;
uniform int u_linear;
in vec2 v_px;
out vec4 o_color;
float hash(vec2 p) { return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453); }
void main() {
    float x = v_px.x, a = v_px.y / 64.0;  // a: 0 at the picture, 1 at the outer edge
    vec3 leather = vec3(0.10, 0.36, 0.18);
    // a rounded band, cel-shaded: a shadow by the picture, a light band toward the outer edge
    vec3 c = leather;
    if (a < 0.25) c = leather * 0.70;
    if (a > 0.62 && a < 0.80) c = mix(leather, vec3(0.32, 0.62, 0.36), 0.45);
    // the pebbled grain: cells of slightly different shades
    vec2 cell = floor(v_px / 5.0);
    c *= 0.93 + 0.12 * hash(cell);
    // the seams: a stitch along each edge, light dashes
    float sx = mod(x, 12.0);
    if ((abs(a - 0.13) < 0.035 || abs(a - 0.87) < 0.035) && sx > 2.0 && sx < 8.0) c = vec3(0.80, 0.74, 0.50);
    // gold studs every 64 px, with a dark rim and a highlight
    float k = mod(x + 32.0, 64.0) - 32.0;
    float r = length(vec2(k, (a - 0.5) * 64.0));
    if (r < 13.0) c = r > 11.0 ? vec3(0.22, 0.14, 0.03)
                 : length(vec2(k + 3.0, (a - 0.5) * 64.0 - 3.5)) < 3.5 ? vec3(1.0, 0.95, 0.70)
                 : r < 7.0 ? vec3(0.93, 0.74, 0.25) : vec3(0.78, 0.56, 0.16);
    // the dark outlines of the toon look on both edges
    if (a < 0.05 || a > 0.95) c = vec3(0.03, 0.10, 0.05);
    if (u_linear != 0) c = pow(c, vec3(2.2));
    o_color = vec4(c, 1.0);
}
)";
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, v);
    glAttachShader(prog, f);
    glLinkProgram(prog);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        xrlog("frame program did not link");
        glDeleteProgram(prog);
        return XR_NULL_HANDLE;
    }
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = s.srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    sc.sampleCount = 1;
    sc.width = kFrameTexW;
    sc.height = kFrameTexH;
    sc.faceCount = 1;
    sc.arraySize = 1;
    sc.mipCount = 1;
    XrSwapchain chain = XR_NULL_HANDLE;
    if (!ok(xrCreateSwapchain(s.session, &sc, &chain), "xrCreateSwapchain (frame)")) {
        glDeleteProgram(prog);
        return XR_NULL_HANDLE;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(chain, 0, &n, nullptr);
    std::vector<XrSwapchainImageOpenGLESKHR> images(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(chain, n, &n, (XrSwapchainImageBaseHeader*)images.data());
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrAcquireSwapchainImage(chain, &acq, &idx)) && XR_SUCCEEDED(xrWaitSwapchainImage(chain, &wait))) {
        GLuint fbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, images[idx].image, 0);
        glViewport(0, 0, GLsizei(kFrameTexW), GLsizei(kFrameTexH));
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glUseProgram(prog);
        glUniform1i(glGetUniformLocation(prog, "u_linear"), s.srgb ? 1 : 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(chain, &rel);
    }
    glDeleteProgram(prog);
    xrlog("screen frame: drawn (%ux%u)", kFrameTexW, kFrameTexH);
    return chain;
}

// The frame's four bars around a screen quad (same pose and size): top and bottom as wide as the
// frame, the sides between them, each turned in its plane so the band's outer edge faces out.
// Returns the layers written.
int frameLayers(const XrPosef& pose, XrExtent2Df size, XrCompositionLayerQuad* out) {
    if (!s.frameSwapchain) {
        static bool tried = false;
        if (tried) return 0;
        tried = true;
        s.frameSwapchain = makeFrameTexture();
        if (!s.frameSwapchain) return 0;
    }
    const float t = 0.02f * size.width;  // the bar's thickness
    const float hw = 0.5f * size.width, hh = 0.5f * size.height;
    struct Bar {
        float x, y, len, roll;
    } bars[4] = {
        {0.0f, hh + 0.5f * t, size.width + 2.0f * t, 0.0f},         // top
        {0.0f, -hh - 0.5f * t, size.width + 2.0f * t, 3.14159265f}, // bottom
        {-hw - 0.5f * t, 0.0f, size.height, 1.5707963f},             // left
        {hw + 0.5f * t, 0.0f, size.height, -1.5707963f},             // right
    };
    for (int i = 0; i < 4; i++) {
        const Bar& b = bars[i];
        XrCompositionLayerQuad& q = out[i];
        q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        q.space = s.space;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = s.frameSwapchain;
        const int32_t w = int32_t(std::min(float(kFrameTexW), std::round(float(kFrameTexH) * b.len / t)));
        q.subImage.imageRect = {{0, 0}, {std::max(w, 1), int32_t(kFrameTexH)}};
        const XrQuaternionf roll{0.0f, 0.0f, std::sin(0.5f * b.roll), std::cos(0.5f * b.roll)};
        const XrQuaternionf& o = pose.orientation;  // o * roll
        q.pose.orientation = {o.w * roll.x + o.x * roll.w + o.y * roll.z - o.z * roll.y,
                              o.w * roll.y - o.x * roll.z + o.y * roll.w + o.z * roll.x,
                              o.w * roll.z + o.x * roll.y - o.y * roll.x + o.z * roll.w,
                              o.w * roll.w - o.x * roll.x - o.y * roll.y - o.z * roll.z};
        q.pose.position = vadd(pose.position, qrot(o, {b.x, b.y, 0.0f}));
        q.size = {b.len, t};
    }
    return 4;
}

void pointerHaptic(int hand, float amplitude) {
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = s.rumble;
    hi.subactionPath = s.hands[hand];
    XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
    v.amplitude = amplitude;
    v.duration = 15000000;  // 15 ms: a tick
    v.frequency = XR_FREQUENCY_UNSPECIFIED;
    xrApplyHapticFeedback(s.session, &hi, (const XrHapticBaseHeader*)&v);
}

void pushMouse(Uint32 type, float x, float y, bool down) {
    SDL_Event e{};
    e.type = type;
    if (type == SDL_EVENT_MOUSE_MOTION) {
        e.motion.x = x;
        e.motion.y = y;
    } else {
        e.button.x = x;
        e.button.y = y;
        e.button.button = SDL_BUTTON_LEFT;
        e.button.down = down;
        e.button.clicks = 1;
    }
    SDL_PushEvent(&e);
}

void ensurePointerTextures() {
    if (!s.cursorSwapchain) s.cursorSwapchain = makePointerTexture(64, 64, 0);
    if (!s.raySwapchain) s.raySwapchain = makePointerTexture(256, 16, 1);
}

// The triggers this frame: which hand points (the last to pull its trigger).
void updateTriggers() {
    for (int h = 0; h < 2; h++) {
        const bool down = s.trig[h] > (s.trigDown[h] ? 0.4f : 0.6f);
        if (down && !s.trigDown[h] && h != s.activeHand) s.activeHand = h;
        s.trigDown[h] = down;
    }
}

// Hand h's aim ray in the LOCAL space.
bool aimRay(int h, XrVector3f* o, XrVector3f* d) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (!s.aimSpace[h] || XR_FAILED(xrLocateSpace(s.aimSpace[h], s.space, s.frame.predictedDisplayTime, &loc)) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
        return false;
    *o = loc.pose.position;
    *d = vnorm(qrot(loc.pose.orientation, {0, 0, -1}));
    return true;
}

// Where a ray meets a quad (either side): its distance, and the point in the quad (u, v from the top
// left, 0..1). False when it misses.
bool rayQuad(XrVector3f o, XrVector3f d, const XrPosef& pose, XrExtent2Df size, float* t, float* u = nullptr,
             float* v = nullptr) {
    const XrVector3f n = qrot(pose.orientation, {0, 0, 1});
    const float dn = vdot(d, n);
    if (std::fabs(dn) < 1e-4f) return false;
    const float tt = vdot(vsub(pose.position, o), n) / dn;
    if (tt <= 0.0f) return false;
    const XrQuaternionf inv{-pose.orientation.x, -pose.orientation.y, -pose.orientation.z, pose.orientation.w};
    const XrVector3f local = qrot(inv, vsub(vadd(o, vscale(d, tt)), pose.position));
    const float uu = local.x / size.width + 0.5f, vv = 0.5f - local.y / size.height;
    if (uu < 0.0f || uu > 1.0f || vv < 0.0f || vv > 1.0f) return false;
    *t = tt;
    if (u) *u = uu;
    if (v) *v = vv;
    return true;
}

XrVector3f latestHeadPos() {
    std::lock_guard lock{s_shared};
    const WqXrHead& h = s_heads[(s_nextTag - 1) % kHeadHistory].head;
    return {h.pos[0], h.pos[1], h.pos[2]};
}

// A ray from o along d, `len` long and `width` wide: a thin strip turned to face the eyes.
void rayLayer(XrVector3f o, XrVector3f d, float len, float width, XrCompositionLayerQuad* out) {
    const XrVector3f mid = vadd(o, vscale(d, 0.5f * len));
    XrVector3f z = vsub(latestHeadPos(), mid);
    z = vnorm(vsub(z, vscale(d, vdot(z, d))));
    const XrVector3f y = vcross(z, d);
    *out = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    out->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    out->space = s.space;
    out->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    out->subImage.swapchain = s.raySwapchain;
    out->subImage.imageRect = {{0, 0}, {256, 16}};
    out->pose.orientation = qfromAxes(d, y, z);
    out->pose.position = mid;
    out->size = {len, width};
}

// The cursor where the ray meets a panel (larger over something to press).
void cursorLayer(XrVector3f at, const XrQuaternionf& orientation, bool big, XrCompositionLayerQuad* out) {
    const XrVector3f n = qrot(orientation, {0, 0, 1});
    *out = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    out->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    out->space = s.space;
    out->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    out->subImage.swapchain = s.cursorSwapchain;
    out->subImage.imageRect = {{0, 0}, {64, 64}};
    out->pose.orientation = orientation;
    out->pose.position = vadd(at, vscale(n, 0.003f));
    const float c = big ? 0.022f : 0.014f;
    out->size = {c, c};
}

// The game's options menu (ImGui) on a panel: the active hand's ray against it, the mouse events for
// ImGui, haptic ticks, and the ray's and the cursor's layers. Returns the layers written.
int updatePointer(const XrPosef& panel, XrExtent2Df size, XrCompositionLayerQuad* out) {
    ensurePointerTextures();
    const int h = s.activeHand;
    XrVector3f o, d;
    if (!aimRay(h, &o, &d)) return 0;
    float len = 2.0f, u = 0.0f, v = 0.0f;
    const bool onPanel = rayQuad(o, d, panel, size, &len, &u, &v);
    if (!onPanel) len = 2.0f;
    if (onPanel) {
        const float mx = u * s_menuW.load(), my = v * s_menuH.load();
        if (std::fabs(mx - s.mouseX) > 0.5f || std::fabs(my - s.mouseY) > 0.5f) {
            pushMouse(SDL_EVENT_MOUSE_MOTION, mx, my, false);
            s.mouseX = mx;
            s.mouseY = my;
        }
    }
    const bool click = s.trigDown[h];
    if (click != s.clickDown && (onPanel || s.clickDown)) {
        pushMouse(click ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP, s.mouseX, s.mouseY, click);
        if (click) pointerHaptic(h, 0.5f);
        s.clickDown = click;
    }
    const bool hovered = onPanel && s_menuHovered.load();
    if (hovered && !s.hoverWas) pointerHaptic(h, 0.15f);
    s.hoverWas = hovered;
    int layers = 0;
    if (s.raySwapchain) rayLayer(o, d, len, 0.004f, &out[layers++]);
    if (onPanel && s.cursorSwapchain) cursorLayer(vadd(o, vscale(d, len)), panel.orientation, hovered, &out[layers++]);
    return layers;
}

// The settings panel (wq_panel.cpp): the active hand's ray and trigger, its ticks; the ray's and the
// cursor's layers. Returns the layers written.
int updatePanelPointer(XrCompositionLayerQuad* out) {
    ensurePointerTextures();
    const int h = s.activeHand;
    XrVector3f o, d;
    if (!aimRay(h, &o, &d)) return 0;
    bool tick = false, hovering = false;
    const float t = wqp::pointer(o, d, s.trigDown[h], &tick, &hovering);
    if (tick) pointerHaptic(h, s.trigDown[h] ? 0.5f : 0.15f);
    int layers = 0;
    XrCompositionLayerQuad panel;
    const bool shown = wqp::layer(s.space, &panel);
    if (s.raySwapchain) rayLayer(o, d, t > 0.0f ? t : 2.0f, 0.004f, &out[layers++]);
    if (t > 0.0f && shown && s.cursorSwapchain) cursorLayer(vadd(o, vscale(d, t)), panel.pose.orientation, hovering, &out[layers++]);
    return layers;
}

// The diorama with no menu open: a faint ray from a hand whose aim is on the HUD's or the dialogues'
// panel (a grip there takes the panel). Returns the layers written.
int updatePanelRays(XrCompositionLayerQuad* out) {
    ensurePointerTextures();
    int layers = 0;
    for (int h = 0; h < 2; h++) {
        XrVector3f o, d;
        if (!s.raySwapchain || !aimRay(h, &o, &d)) continue;
        // the window's HUD covers the window: its ray only with the trigger held (grip + trigger takes it)
        if (s.settings.window && !s.grabbed[h] && s.trig[h] <= 0.4f) continue;
        float t = 0.0f, best = 0.0f;
        if (s.hudShown && rayQuad(o, d, s.hudPanel, s.hudSize, &t)) best = t;
        if (s.dialogueShown && rayQuad(o, d, s.dialoguePanel, s.dialogueSize, &t) && (best == 0.0f || t < best)) best = t;
        if (best > 0.0f || s.grabbed[h]) rayLayer(o, d, best > 0.0f ? best : 0.3f, 0.0022f, &out[layers++]);
    }
    return layers;
}

// The panel a hand takes with its grip: the one its ray is on, or its hand is at. 0 none, 1 the HUD,
// 2 the dialogues.
int panelUnderHand(int h, XrVector3f hand) {
    XrVector3f o, d;
    float t = 0.0f, best = 0.0f;
    int which = 0;
    if (aimRay(h, &o, &d)) {
        if (s.hudShown && rayQuad(o, d, s.hudPanel, s.hudSize, &t)) best = t, which = 1;
        if (s.dialogueShown && rayQuad(o, d, s.dialoguePanel, s.dialogueSize, &t) && (best == 0.0f || t < best)) which = 2;
        if (which) return which;
    }
    // the hand itself at a panel: within 8 cm of it, in front or behind
    auto near = [&](const XrPosef& pose, XrExtent2Df size) {
        const XrQuaternionf inv{-pose.orientation.x, -pose.orientation.y, -pose.orientation.z, pose.orientation.w};
        const XrVector3f l = qrot(inv, vsub(hand, pose.position));
        return std::fabs(l.z) < 0.08f && std::fabs(l.x) < 0.5f * size.width && std::fabs(l.y) < 0.5f * size.height;
    };
    if (s.dialogueShown && near(s.dialoguePanel, s.dialogueSize)) return 2;
    if (s.hudShown && near(s.hudPanel, s.hudSize)) return 1;
    return 0;
}

float headingOf(const XrQuaternionf& q) {
    // the forward (-z) on the ground: its heading, positive to the right
    const float fx = -2.0f * (q.x * q.z + q.w * q.y), fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    return std::atan2(fx, -fz);
}

float wrapPi(float a) {
    while (a > 3.14159265f) a -= 6.28318531f;
    while (a < -3.14159265f) a += 6.28318531f;
    return a;
}

void saveModel() {
    const Settings& st = s.settings;
    char v[32];
    snprintf(v, sizeof v, "%.3f", st.tableX);
    wq_xr_set("bubble_x", v);
    snprintf(v, sizeof v, "%.3f", st.tableHeight);
    wq_xr_set("bubble_height", v);
    snprintf(v, sizeof v, "%.3f", st.tableDistance);
    wq_xr_set("bubble_distance", v);
    snprintf(v, sizeof v, "%.1f", std::remainder(st.tableYaw, 360.0f));
    wq_xr_set("bubble_yaw", v);
    snprintf(v, sizeof v, "%.2f", st.tableWidth);
    wq_xr_set("bubble_size", v);
}

void saveWindow() {
    const Settings& st = s.settings;
    char v[32];
    snprintf(v, sizeof v, "%.3f", st.windowX);
    wq_xr_set("window_x", v);
    snprintf(v, sizeof v, "%.3f", st.windowHeight);
    wq_xr_set("window_height", v);
    snprintf(v, sizeof v, "%.3f", st.windowDistance);
    wq_xr_set("window_distance", v);
    snprintf(v, sizeof v, "%.1f", st.windowYaw);
    wq_xr_set("window_yaw", v);
    snprintf(v, sizeof v, "%.2f", st.windowWidth);
    wq_xr_set("window_width", v);
}

// The window's pose in the room (its middle, turned about the vertical) and its half sizes.
XrPosef windowPose(const Settings& st) {
    const float yaw = st.windowYaw * 0.0174532925f;
    XrPosef p;
    p.orientation = {0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
    p.position = {st.windowX, st.windowHeight, -st.windowDistance};
    return p;
}

// A point of the window's own space (x right, y up, z toward the player) in the room.
XrVector3f onWindow(const Settings& st, float x, float y, float z) {
    const XrPosef p = windowPose(st);
    return vadd(p.position, qrot(p.orientation, {x, y, z}));
}

// The giant screen's pose in the room (its middle, turned about the vertical), as the window's.
XrPosef screenPose(const Settings& st) {
    const float yaw = st.screenYaw * 0.0174532925f;
    XrPosef p;
    p.orientation = {0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
    p.position = {st.screenX, st.height, -st.distance};
    return p;
}

XrVector3f onScreen(const Settings& st, float x, float y, float z) {
    const XrPosef p = screenPose(st);
    return vadd(p.position, qrot(p.orientation, {x, y, z}));
}

void saveAmbient() {
    const Settings& st = s.settings;
    char v[32];
    snprintf(v, sizeof v, "%.3f", st.ambientX);
    wq_xr_set("ambient_x", v);
    snprintf(v, sizeof v, "%.3f", st.ambientY);
    wq_xr_set("ambient_y", v);
    snprintf(v, sizeof v, "%.3f", st.ambientZ);
    wq_xr_set("ambient_z", v);
    snprintf(v, sizeof v, "%.1f", st.ambientYaw);
    wq_xr_set("ambient_yaw", v);
    snprintf(v, sizeof v, "%.2f", st.ambientScale);
    wq_xr_set("ambient_scale", v);
}

void saveScreen() {
    const Settings& st = s.settings;
    char v[32];
    snprintf(v, sizeof v, "%.3f", st.screenX);
    wq_xr_set("screen_x", v);
    snprintf(v, sizeof v, "%.3f", st.height);
    wq_xr_set("height", v);
    snprintf(v, sizeof v, "%.3f", st.distance);
    wq_xr_set("distance", v);
    snprintf(v, sizeof v, "%.1f", st.screenYaw);
    wq_xr_set("screen_yaw", v);
    snprintf(v, sizeof v, "%.2f", st.width);
    wq_xr_set("width", v);
    snprintf(v, sizeof v, "%.2f", st.screenScale);
    wq_xr_set("screen_scale", v);
}

// The D-pad's cancel (grip + a face button right as the grip closed, 1.1.6): hand h lets go of what it
// holds; what it alone held goes back to its pose and size when that grip closed (gripSnap, only those
// fields: the other hand's, the sticks' and the file's own changes stay), nothing written. What both
// hands hold (both on the window's HUD, on a panel, or in the same drag) is only let go of: the other
// hand goes on from where it is. The grip holds nothing more until let go (gripCombo).
void cancelGrab(int h, bool window, bool diorama, bool ambient) {
    Settings& st = s.settings;
    const Settings& was = s.gripSnap[h];
    const int other = 1 - h;
    const bool held = s.gripDown[h];  // false: the grip closes this frame, nothing taken yet
    if (held && s.grabbed[h]) {
        const bool shared = s.grabbed[other] == s.grabbed[h] && s.grabWindow[other] == s.grabWindow[h];
        if (!shared) {
            if (s.grabWindow[h]) {
                memcpy(st.windowHudPose, was.windowHudPose, sizeof(st.windowHudPose));
                st.windowHudScale = was.windowHudScale;
            } else if (s.grabbed[h] == 1) {
                memcpy(st.hudPose, was.hudPose, sizeof(st.hudPose));
            } else {
                memcpy(st.dialogueOffset, was.dialogueOffset, sizeof(st.dialogueOffset));
            }
        }
        if (s.grabWindow[h]) s.whHands = 0;  // the other hand takes the HUD again from where it is, unsaved
    } else if (held && (s.dragHands & (1 << h))) {
        const bool shared = (s.dragHands & (1 << other)) != 0;
        if (!shared) {
            if (s.dragAmbient || (!diorama && !(window && st.immersive) && ambient && st.ambientMove && !s.aimScreen)) {
                st.ambientX = was.ambientX, st.ambientY = was.ambientY, st.ambientZ = was.ambientZ;
                st.ambientYaw = was.ambientYaw, st.ambientScale = was.ambientScale;
            } else if (window) {
                st.windowX = was.windowX, st.windowHeight = was.windowHeight, st.windowDistance = was.windowDistance;
                st.windowYaw = was.windowYaw, st.windowWidth = was.windowWidth;
            } else if (!diorama) {
                st.screenX = was.screenX, st.height = was.height, st.distance = was.distance;
                st.screenYaw = was.screenYaw, st.width = was.width;
            } else {
                st.tableX = was.tableX, st.tableHeight = was.tableHeight, st.tableDistance = was.tableDistance;
                st.tableYaw = was.tableYaw, st.tableWidth = was.tableWidth;
            }
        }
    }
    // the right stick's scale and the left stick's camera height while only this grip was held: back too
    if (held && !s.gripDown[other]) {
        if (s.stickScale == 1) st.tableSpan = was.tableSpan;
        if (s.stickScale == 2) st.windowScale = was.windowScale;
        if (s.stickScale == 8) st.immersiveLink = was.immersiveLink;
        if (s.stickScale == 3) st.ambientScale = was.ambientScale;
        if (s.stickScale == 4) {
            st.screenScale = was.screenScale;
            st.bowStereoStrength = was.bowStereoStrength;
        }
        s.stickScale = 0;
        if (s.stickLift) st.windowLift = was.windowLift, st.immersiveLift = was.immersiveLift;
        s.stickLift = false;
        if (s.stickDepth) st.windowDepth = was.windowDepth, st.immersiveDepth = was.immersiveDepth;
        s.stickDepth = false;
    }
    if (h == 0 && s.stickCam) {  // the left stick's camera: the left grip's alone
        st.screenCamDepth = was.screenCamDepth;
        s.stickCam = false;
    }
    s.sizeShownUntil = 0;
    s.labelWhat = 0;
    s.gripCombo[h] = true;
    s.gripDown[h] = false;
    s.grabbed[h] = 0;
    s.grabWindow[h] = false;
    // the drag: with the other hand still on it, the hands' change is taken again from it (its own drag
    // anchored where it is; two hands sizing the ambience end, their size saved); else nothing held
    const int remaining = s.dragHands & ~(1 << h);
    if (s.dragHands & (1 << h)) {
        if (remaining) {
            s.dragHands = 0x80;  // not a hands' mask: updateGrips's change of hands runs again
        } else {
            s.dragHands = 0;
            s.dragAmbient = false;
        }
        s.dragging = false;
    }
    publishSettings();
}

void saveWindowHud() {
    const Settings& st = s.settings;
    char v[64];
    snprintf(v, sizeof v, "%.3f,%.3f,%.3f,%.1f", st.windowHudPose[0], st.windowHudPose[1], st.windowHudPose[2],
             st.windowHudPose[3]);
    wq_xr_set("window_hud_pose", v);
    snprintf(v, sizeof v, "%.2f", st.windowHudScale);
    wq_xr_set("window_hud_scale", v);
}

// The window's HUD held by the grips on it (1.1.4; updateGrips takes the hands whose grip closed with
// their trigger held and their ray or the hand on it: grip alone holds the window): one hand moves it (its move in the window's own space) and turns it about
// the vertical (the hand's turn), both also size it (their distance); grip + the right stick's click puts
// it back (where the window puts it, its size). Saved (window_hud_pose, window_hud_scale) when let go.
void windowHudGrips(const XrSpaceLocation loc[2], const bool valid[2], bool click) {
    Settings& st = s.settings;
    const int hands = (s.grabbed[0] == 1 && s.grabWindow[0] && valid[0] ? 1 : 0) |
                      (s.grabbed[1] == 1 && s.grabWindow[1] && valid[1] ? 2 : 0);
    auto save = [&]() { saveWindowHud(); };
    const XrVector3f a = loc[0].pose.position, b = loc[1].pose.position;
    const XrVector3f at = hands == 3 ? vscale(vadd(a, b), 0.5f) : hands == 1 ? a : b;
    const float heading = hands == 3 ? std::atan2(b.z - a.z, b.x - a.x)
                                     : headingOf(loc[hands == 1 ? 0 : 1].pose.orientation);
    const float span = hands == 3 ? std::sqrt(vdot(vsub(b, a), vsub(b, a))) : 0.0f;
    if (hands != s.whHands) {
        if (!hands) {
            save();
        } else {
            memcpy(s.whFrom, st.windowHudPose, sizeof(s.whFrom));
            s.whScale = st.windowHudScale;
            s.whHand = at;
            s.whHeading = heading;
            s.whSpan = span;
            xrlog("grip: %s the window's HUD", hands == 3 ? "both hands on" : "moving");
        }
        s.whHands = hands;
    }
    if (!hands) {
        s.whClickWas = click;
        return;
    }
    if (click && !s.whClickWas) {
        st.windowHudPose[0] = st.windowHudPose[1] = st.windowHudPose[2] = st.windowHudPose[3] = 0.0f;
        st.windowHudScale = 1.0f;
        memcpy(s.whFrom, st.windowHudPose, sizeof(s.whFrom));
        s.whScale = 1.0f;
        s.whHand = at;
        s.whHeading = heading;
        s.whSpan = span;
        xrlog("grip: the window's HUD back in its place");
    } else {
        // the hands' move in the window's own space
        const XrQuaternionf q = windowPose(st).orientation;
        const XrVector3f d = qrot({-q.x, -q.y, -q.z, q.w}, vsub(at, s.whHand));
        st.windowHudPose[0] = clampf(s.whFrom[0] + d.x, -5.0f, 5.0f);
        st.windowHudPose[1] = clampf(s.whFrom[1] + d.y, -5.0f, 5.0f);
        st.windowHudPose[2] = clampf(s.whFrom[2] + d.z, -5.0f, 5.0f);
        float yaw = s.whFrom[3] - wrapPi(heading - s.whHeading) * 57.2957795f;
        while (yaw > 180.0f) yaw -= 360.0f;
        while (yaw < -180.0f) yaw += 360.0f;
        st.windowHudPose[3] = yaw;
        if (hands == 3 && s.whSpan > 0.05f) st.windowHudScale = clampf(s.whScale * span / s.whSpan, 0.2f, 5.0f);
    }
    s.whClickWas = click;
    publishSettings();
}

// 2.5: the model's HUD held by both grips (each taken with its ray or hand on it): the hands' middle moves it, and with
// both triggers held too their distance sizes it (hud_width, its height after it), as the window's HUD by both
// hands (windowHudGrips). The triggers kept from the game while both hold it. Saved (hud_pose, hud_width) when a hand
// lets go; the hand still holding it moves it from there.
void hudBothGrips(const XrSpaceLocation loc[2], const bool valid[2]) {
    Settings& st = s.settings;
    const bool both = s.grabbed[0] == 1 && s.grabbed[1] == 1 && !s.grabWindow[0] && !s.grabWindow[1] && valid[0] &&
                      valid[1];
    const XrVector3f a = loc[0].pose.position, b = loc[1].pose.position;
    const XrVector3f mid = vscale(vadd(a, b), 0.5f);
    const float span = std::sqrt(vdot(vsub(b, a), vsub(b, a)));
    const bool sizing = both && s.trig[0] > 0.6f && s.trig[1] > 0.6f;
    if (both != s.hbOn || (both && sizing != s.hbSizing)) {
        if (both) {
            // from here: where it is and its size now, the hands where they are
            memcpy(s.hbFrom, st.hudPose, sizeof(s.hbFrom));
            s.hbWidth = st.hudWidth;
            s.hbMid = mid;
            s.hbSpan = span;
            if (!s.hbOn) xrlog("grip: both hands on the HUD (both triggers too: its size)");
        } else {
            // a hand let go: saved; the other one, if it still holds it, moves it from where it is now
            char v[64];
            snprintf(v, sizeof v, "%.3f,%.3f,%.3f,%.1f", st.hudPose[0], st.hudPose[1], st.hudPose[2], st.hudPose[3]);
            wq_xr_set("hud_pose", v);
            snprintf(v, sizeof v, "%.3f", st.hudWidth);
            wq_xr_set("hud_width", v);
            xrlog("grip: the HUD let go, %.2f m across", st.hudWidth);
            for (int h = 0; h < 2; h++)
                if (s.grabbed[h] == 1 && !s.grabWindow[h]) {
                    s.grabHand[h] = loc[h].pose.position;
                    for (int i = 0; i < 3; i++) s.grabOffset[h][i] = st.hudPose[i];
                }
        }
        s.hbOn = both;
        s.hbSizing = sizing;
    }
    if (!both) return;
    for (int h = 0; h < 2; h++) s.whTrigHold[h] = true;  // (the game gets them back once let go and released)
    const XrVector3f d = vsub(mid, s.hbMid);
    st.hudPose[0] = s.hbFrom[0] + d.x;
    st.hudPose[1] = s.hbFrom[1] + d.y;
    st.hudPose[2] = s.hbFrom[2] + d.z;
    const XrVector3f head = latestHeadPos();
    st.hudPose[3] = std::atan2(head.x - st.hudPose[0], head.z - st.hudPose[2]) * 57.2957795f;
    if (sizing && s.hbSpan > 0.05f) {
        const float w = clampf(s.hbWidth * span / s.hbSpan, 0.2f, 3.0f);
        // a tick every 10% of the size it had
        if (int(std::floor(w / s.hbWidth * 10.0f)) != int(std::floor(st.hudWidth / s.hbWidth * 10.0f))) {
            pointerHaptic(0, 0.15f);
            pointerHaptic(1, 0.15f);
        }
        st.hudWidth = w;
    }
    publishSettings();
}

// The grips, in every mode (fase 2). Pressed with the hand's ray (or the hand) on the HUD's or the
// dialogues' panel (the diorama): the panel follows the hand (the HUD turned to face the player), saved
// on release. Otherwise on what the mode shows (the model, the window, the giant screen, or the screen's
// ambience with ambient_move): one hand moves it and turns it about the vertical (the right stick's click
// while holding puts it back); both hands move, turn and scale it, with a tick every 10% and its size
// shown. With a grip held the right stick scales the world (stickScale), and in the window the left stick
// up or down raises or lowers the game camera in it (window_lift, 1.1.1); on the giant screen, the left
// grip and the left stick up or down bring the game camera closer or farther (screen_cam_depth, 1.1.9).
// Saved to xr.ini on release.
// During the title's flat screen (intro_2d) the grips hold the screen whatever the mode.
void updateGrips(float gripL, float gripR, bool click, XrVector2f* stick, XrVector2f* moveStick) {
    XrSpaceLocation loc[2] = {{XR_TYPE_SPACE_LOCATION}, {XR_TYPE_SPACE_LOCATION}};
    const XrSpace spaces[2] = {s.handSpaceL, s.handSpace};
    bool valid[2];
    for (int h = 0; h < 2; h++) {
        valid[h] = spaces[h] && XR_SUCCEEDED(xrLocateSpace(spaces[h], s.space, s.frame.predictedDisplayTime, &loc[h])) &&
                   (loc[h].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                   (loc[h].locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
    }
    Settings& st = s.settings;
    // the mode shown: the title's flat screen is the giant screen, with no ambience
    // (a cutscene: the screen shown, 1.1.8; aiming the bow too, 1.2.1)
    const bool flat = s_introFlat.load() || s_cineScreen.load() || s_bowScreen.load();
    const bool window = st.window && !flat, diorama = st.diorama && !flat, ambient = st.ambient && !flat;
    if (flat != s.flatWas) {
        // the title began or ended with a grip held: what was held is no longer shown; the drag stops
        // unsaved (xr.ini read again: no values of the one mixed into the other's) and starts afresh
        s.flatWas = flat;
        // a panel held: let go (the window's HUD saved first), 1.1.4
        if (s.whHands) saveWindowHud();
        s.whHands = 0;
        s.grabbed[0] = s.grabbed[1] = 0;
        s.grabWindow[0] = s.grabWindow[1] = false;
        // the aim ended with the bow's depth in the stick: kept, and the stick goes on to nothing else
        if (s.stickScale == 4 && s.stickBow) {
            char v[32];
            snprintf(v, sizeof v, "%.3f", st.bowStereoStrength);
            wq_xr_set("bow_stereo_strength", v);
            s.stickHold = true;
        }
        if (s.dragHands || s.dragAmbient || s.stickScale) {
            s.dragHands = 0;
            s.dragging = s.dragAmbient = false;
            s.stickScale = 0;
            s_settingsDirty = true;
            xrlog("grip: the drag cut (the title's flat screen %s)", flat ? "began" : "ended");
        }
    }
    // The GC's D-pad (1.1.6): the grip and a face button of the same hand, the left's X down, the right's
    // B left and A right, while the button is held (at least kDpadLeastNs, for the game to see its press);
    // the left's Y is the settings panel instead (1.1.9; the D-pad up is L3, updatePad). Pressed within kComboStillNs of the grip closing and before the hand moved kComboMove or
    // turned kComboTurn, what that grip alone took goes back where it was (its pose and size as they were
    // then; nothing written to xr.ini) and the grip holds nothing more until let go; what both hands hold
    // is only let go by it. Pressed after, while it moves something, the button is ignored. Either way
    // not the game's (updatePad).
    constexpr uint64_t kComboStillNs = 1000000000ull;
    constexpr float kComboMove = 0.025f, kComboTurn = 10.0f * 0.0174532925f;
    {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t now = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
        // face: A, B, X, Y; the D-pad: up, down, left, right
        static const int kBtn[2][2] = {{3, 2}, {1, 0}};   // per hand: (its first, its second) button
        static const int kDir[2][2] = {{-1, 1}, {2, 3}};  // left: Y the panel, X down; right: B left, A right
        static const char* kBtnName[4] = {"A", "B", "X", "Y"};
        static const char* kDirName[4] = {"up", "down", "left", "right"};
        for (int h = 0; h < 2; h++) {
            for (int k = 0; k < 2; k++) {
                const int bi = kBtn[h][k], di = kDir[h][k];
                const bool press = s.face[bi] && !s.faceWas[bi];
                // (the grip closing in this same frame: nothing taken yet)
                const bool gripNow = s.gripDown[h] || (h == 0 ? gripL : gripR) > 0.35f;
                if (press && gripNow && !s.gripCombo[h] && valid[h]) {
                    bool still = true;
                    if (s.gripDown[h]) {
                        if (now - s.gripNs[h] >= kComboStillNs) still = false;
                        const XrVector3f dp = vsub(loc[h].pose.position, s.gripAt[h].position);
                        const XrQuaternionf& q0 = s.gripAt[h].orientation;
                        const XrQuaternionf& q1 = loc[h].pose.orientation;
                        const float dot = std::fabs(q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w);
                        const float turn = 2.0f * std::acos(std::min(dot, 1.0f));
                        still = still && std::sqrt(vdot(dp, dp)) < kComboMove && turn < kComboTurn;
                    }
                    if (still) {
                        cancelGrab(h, window, diorama, ambient);
                        xrlog("grip + %s: its grab cancelled", kBtnName[bi]);
                    }
                }
                if (di < 0) {
                    // (always, not only as the grip closes: the panel opens whatever that grip holds)
                    if (press && gripNow) s.panelAsked = true;
                } else if (s.gripCombo[h] && s.face[bi]) {
                    if (press) {
                        s.dpadUntil[di] = now + kDpadLeastNs;
                        xrlog("grip + %s: the D-pad %s", kBtnName[bi], kDirName[di]);
                    }
                    s.dpad[di] = true;
                } else {
                    s.dpad[di] = false;
                }
            }
        }
        for (int i = 0; i < 4; i++) s.faceWas[i] = s.face[i];
    }
    const float g[2] = {gripL, gripR};
    for (int h = 0; h < 2; h++) {
        // (a grip that made the D-pad holds nothing until let go, 1.1.6)
        if (s.gripCombo[h] && g[h] < 0.4f) s.gripCombo[h] = false;
        const bool down = !s.gripCombo[h] && valid[h] && g[h] > (s.gripDown[h] ? 0.4f : 0.6f);
        if (down && !s.gripDown[h]) {
            // where the hand and the settings were as the grip closed (the D-pad's cancel, 1.1.6)
            s.gripAt[h] = loc[h].pose;
            s.gripSnap[h] = st;
            timespec ts{};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            s.gripNs[h] = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
        }
        // (the window's HUD too, 1.1.4: windowHudGrips moves it; there the grip takes it only with the
        // trigger held, grip alone holding the window: the HUD over the window covers all of it)
        // 1.1.5: the trigger pressed with the grip already held takes the HUD too (grip then trigger,
        // the natural order: 1.1.4 took it only with the trigger held first, and a grip first took the
        // window); with window_hud_move any grip in the window takes the HUD, wherever it points
        const bool trigNow = s.trig[h] > 0.6f;
        const bool trigPress = trigNow && !s.trigWas[h];
        s.trigWas[h] = trigNow;
        const bool hudMove = window && st.windowHudMove;
        // 2.5: in the model too, the trigger pressed with the grip held takes the HUD (grip + trigger: the HUD, in
        // every mode)
        const bool take = !s.grabbed[h] && down &&
                          (hudMove ? !s.gripDown[h]
                                   : diorama ? !s.gripDown[h] || trigPress
                                             : window && trigNow && (!s.gripDown[h] || trigPress));
        // the trigger on the window's HUD with the grip held, before it takes it: not the game's (it
        // gets its L or R from about half way, the grab at 0.6), 1.1.5
        if (window && down && !s.grabbed[h] && !hudMove && s.trig[h] > 0.2f &&
            panelUnderHand(h, loc[h].pose.position) == 1)
            s.whTrigHold[h] = true;
        if (take) {
            // (window_hud_move: only while the HUD shows; else the grip holds the window)
            int panel = hudMove ? (s.hudShown ? 1 : 0) : panelUnderHand(h, loc[h].pose.position);
            // 2.5: both hands with grip + trigger take the HUD wherever their rays are (to size it): the window's HUD
            // moved or sized in the immersive mode (window_hud_pose being both's) stood elsewhere in the window, and the
            // grips took the window. One hand alone takes it only with its ray or the hand on it, as before (one hand
            // alone anywhere took it by chance, a trigger held for the game, and turned it out of sight)
            const int o = 1 - h;
            const bool otherReady = s.gripDown[o] && s.trig[o] > 0.6f && (s.grabbed[o] == 0 || s.grabbed[o] == 1);
            const bool byTrigger = trigNow && otherReady && s.hudShown && (window || diorama) && panel != 2;
            if (byTrigger) panel = 1;
            if (diorama && s.gripDown[h] && !byTrigger) panel = 0;  // (the model's grip held: only by the trigger)
            if (panel) {
                s.grabbed[h] = panel;
                s.grabWindow[h] = window;
                // its trigger not the game's while the HUD is held, whichever way it was taken
                if (window || byTrigger) s.whTrigHold[h] = true;
                s.grabHand[h] = loc[h].pose.position;
                const float* from = panel == 1 ? st.hudPose : st.dialogueOffset;
                for (int i = 0; i < 3; i++) s.grabOffset[h][i] = from[i];
                // 2.5: the other hand, holding what its grip took with its trigger held, takes the HUD with it
                if (byTrigger && s.grabbed[o] == 0 && valid[o]) {
                    s.grabbed[o] = 1;
                    s.grabWindow[o] = window;
                    s.whTrigHold[o] = true;
                    s.grabHand[o] = loc[o].pose.position;
                    for (int i = 0; i < 3; i++) s.grabOffset[o][i] = from[i];
                }
                pointerHaptic(h, 0.3f);
                if (!window) xrlog("grip: moving the %s", panel == 1 ? "HUD" : "dialogues");
            }
        }
        if (!down && s.grabbed[h] && s.grabWindow[h]) {
            s.grabbed[h] = 0;  // windowHudGrips saves it when no hand holds it
            s.grabWindow[h] = false;
        } else if (!down && s.grabbed[h]) {
            char v[64];
            if (s.grabbed[h] == 1) {
                snprintf(v, sizeof v, "%.3f,%.3f,%.3f,%.1f", st.hudPose[0], st.hudPose[1], st.hudPose[2], st.hudPose[3]);
                wq_xr_set("hud_pose", v);
            } else {
                snprintf(v, sizeof v, "%.3f,%.3f,%.3f", st.dialogueOffset[0], st.dialogueOffset[1], st.dialogueOffset[2]);
                wq_xr_set("dialogue_offset", v);
            }
            s.grabbed[h] = 0;
        }
        s.gripDown[h] = down;
        if (s.grabbed[h] && valid[h] && !s.grabWindow[h] && !s.hbOn) {
            const XrVector3f dp = vsub(loc[h].pose.position, s.grabHand[h]);
            float* to = s.grabbed[h] == 1 ? st.hudPose : st.dialogueOffset;
            to[0] = s.grabOffset[h][0] + dp.x;
            to[1] = s.grabOffset[h][1] + dp.y;
            to[2] = s.grabOffset[h][2] + dp.z;
            if (s.grabbed[h] == 1) {
                const XrVector3f head = latestHeadPos();
                st.hudPose[3] = std::atan2(head.x - to[0], head.z - to[2]) * 57.2957795f;
            }
            publishSettings();
        }
    }
    if (!window) hudBothGrips(loc, valid);
    if (window) {
        windowHudGrips(loc, valid, click);
    } else if (s.whHands) {
        // the mode left the window with its HUD held: saved, let go (1.1.4)
        saveWindowHud();
        s.whHands = 0;
        for (int h = 0; h < 2; h++)
            if (s.grabWindow[h]) s.grabbed[h] = 0, s.grabWindow[h] = false;
    }
    // 2.5: the window's ambience too (not the immersive mode's): the grips with no ray on the window hold it, as the
    // giant screen's (before, both hands off the window only sized it, and one hand moved the window)
    const bool ambientHeld = !diorama && !(window && st.immersive) && ambient && st.ambientMove;
    // a hand's ray on the giant screen, or on the window (a little beyond its edges)
    auto aimOnScreen = [&]() {
        const XrPosef frame = window ? windowPose(st) : screenPose(st);
        const float w = (window ? st.windowWidth : st.width) * 1.2f;
        const XrExtent2Df size{w, w * 9.0f / 16.0f};
        for (int h = 0; h < 2; h++) {
            XrVector3f o, d;
            float t = 0.0f;
            if (aimRay(h, &o, &d) && rayQuad(o, d, frame, size, &t)) return true;
        }
        return false;
    };
    // With a grip held, the right stick scales the world (not the game's camera meanwhile): the model's
    // span (bubble_span), the window's scale (window_scale), the screen's ambience (ambient_scale), or
    // the screen's width when it has none. Forward makes the world larger, smoothly (twice or half as
    // large in a second at full tilt), with a soft tick every 10%; saved when the grips are let go.
    // With ambient_move (1.1.2): the screen's width when a ray is on the screen as it starts, else the
    // ambience (kept while the grips stay held).
    const bool held = s.gripDown[0] || s.gripDown[1];
    if (!held) s.stickHold = false;
    // 1.5: the stick already off its centre as the grip closed (the camera being turned, the grip only
    // rested on): no scale until it comes back to the centre. A grip resting while the stick turned the
    // camera shrank the model's world to its 300 m, to all but nothing, saved on release.
    {
        const bool off = stick != nullptr && (std::fabs(stick->x) > 0.25f || std::fabs(stick->y) > 0.25f);
        if (held && !s.stickHeldWas && off) s.stickOffAtGrip = true;
        if (!held || !off) s.stickOffAtGrip = false;
        s.stickHeldWas = held;
    }
    if (held && stick != nullptr) {
        const float y = stick->y;
        *stick = {0.0f, 0.0f};
        if (std::fabs(y) > 0.25f && !s.stickHold && !s.stickOffAtGrip) {
            int what = diorama ? 1 : window ? (st.immersive ? 8 : 2) : ambient ? 3 : 4;
            if (what == 3 && ambientHeld)
                what = s.stickScale == 3 || s.stickScale == 4 ? s.stickScale : aimOnScreen() ? 4 : 3;
            if (s.stickScale != what) s.stickBow = what == 4 && s_bowScreen.load();
            const bool bow = what == 4 && s.stickBow;
            float* v = what == 8 ? &st.immersiveLink : what == 1 ? &st.tableSpan : what == 2 ? &st.windowScale : what == 3 ? &st.ambientScale
                       : bow ? &st.bowStereoStrength : &st.screenScale;
            const float lo = what == 8 ? 0.3f : bow ? 0.004f : what == 1 ? 5.0f : what == 2 ? 0.25f : what == 3 ? 0.1f : 0.25f;
            const float hi = what == 8 ? 1.0f : bow ? 0.30f : what == 1 ? 300.0f : what == 2 ? 20.0f : what == 3 ? 10.0f : 20.0f;
            if (s.stickScale != what) {
                s.stickScale = what;
                s.stickTick = *v;
                xrlog("grip: the right stick scales %s", what == 1 ? "the model's world" : what == 2 ? "the window's world"
                                                         : what == 3 ? "the ambience" : bow ? "the bow's 3D depth" : "the screen's world");
            }
            const int hz = activeRefresh(st);
            const float dt = hz > 0 ? 1.0f / float(hz) : 1.0f / 72.0f;
            const float k = std::exp2((std::fabs(y) - 0.25f) / 0.75f * dt * (y > 0.0f ? 1.0f : -1.0f));
            const float before = *v;
            // the span, the window's and the screen's scale are the game's metres per metre: fewer, the world larger
            *v = clampf(what == 1 || what == 2 || what == 4 ? *v / k : *v * k, lo, hi);
            // both hands sizing the same thing go on from it
            const bool ambientDragged = s.dragAmbient || (ambientHeld && !s.aimScreen);
            if (s.dragging && s.dragSize > 0.0f && before > 0.0f && what == 3 && ambientDragged)
                s.dragSize *= *v / before;
            if (std::fabs(*v / s.stickTick - 1.0f) >= 0.1f) {
                s.stickTick = *v;
                pointerHaptic(0, 0.15f);
                pointerHaptic(1, 0.15f);
            }
            s.sizeShownUntil = SDL_GetTicks() + 1500;
            s.labelWhat = what;
            publishSettings();
        }
    }
    // The window (1.1.1): with the right grip held, the left stick up or down raises or lowers the game
    // camera in it (window_lift; Link does not move meanwhile), 0.1 m of the room a second at full tilt, a
    // soft tick every 5 cm; saved when the grips are let go. With the left grip alone it changes the
    // window's depth (window_depth, 1.2.2), as the panel's stepper: up more, 0.3 m a second at full tilt,
    // a soft tick every 10 cm
    if (held && window && moveStick != nullptr) {
        const float y = moveStick->y;
        *moveStick = {0.0f, 0.0f};
        if (std::fabs(y) > 0.25f && s.gripDown[0] && !s.gripDown[1]) {
            if (!s.stickDepth) {
                s.stickDepth = true;
                xrlog("grip: the left stick changes the window's depth");
            }
            const int hz = activeRefresh(st);
            const float dt = hz > 0 ? 1.0f / float(hz) : 1.0f / 72.0f;
            // the immersive mode's camera: a metre a second, either way
            float& depth = st.immersive ? st.immersiveDepth : st.windowDepth;
            const float before = depth;
            const float top = st.immersive ? 1.0f : 0.3f;
            const float speed = (std::fabs(y) - 0.25f) / 0.75f * (y > 0.0f ? top : -top);
            // the stepper's range; a larger value written in xr.ini does not jump down to it
            depth = st.immersive ? clampf(before + speed * dt, -5.0f, 5.0f)
                                 : clampf(before + speed * dt, 0.1f, std::max(2.0f, before));
            if (std::floor(before / 0.1f + 0.5f) != std::floor(depth / 0.1f + 0.5f)) {
                pointerHaptic(0, 0.15f);
                pointerHaptic(1, 0.15f);
            }
            s.sizeShownUntil = SDL_GetTicks() + 1500;
            s.labelWhat = 7;
            publishSettings();
        } else if (std::fabs(y) > 0.25f) {
            if (!s.stickLift) {
                s.stickLift = true;
                xrlog("grip: the left stick raises and lowers the window's camera");
            }
            const int hz = activeRefresh(st);
            const float dt = hz > 0 ? 1.0f / float(hz) : 1.0f / 72.0f;
            float& lift = st.immersive ? st.immersiveLift : st.windowLift;
            const float before = lift;
            const float speed = (std::fabs(y) - 0.25f) / 0.75f * (y > 0.0f ? 0.1f : -0.1f);
            lift = clampf(lift + speed * dt, -kWindowLiftMax, kWindowLiftMax);
            if (std::floor(before / 0.05f + 0.5f) != std::floor(lift / 0.05f + 0.5f)) {
                pointerHaptic(0, 0.15f);
                pointerHaptic(1, 0.15f);
            }
            s.sizeShownUntil = SDL_GetTicks() + 1500;
            s.labelWhat = 5;
            publishSettings();
        }
    }
    if (!held && s.stickLift) {
        char v[32];
        snprintf(v, sizeof v, "%.3f", st.immersive ? st.immersiveLift : st.windowLift);
        wq_xr_set(st.immersive ? "immersive_lift" : "window_lift", v);
        s.stickLift = false;
    }
    if (!held && s.stickDepth) {
        char v[32];
        snprintf(v, sizeof v, "%.2f", st.immersive ? st.immersiveDepth : st.windowDepth);
        wq_xr_set(st.immersive ? "immersive_depth" : "window_depth", v);
        s.stickDepth = false;
    }
    // The giant screen (1.1.9, Pantalla and Pantalla 3D): with the left grip held, the left stick up or down
    // brings the game camera closer or farther (screen_cam_depth; Link does not move meanwhile), a metre of
    // the game a second at full tilt, a soft tick every 25 cm; saved when that grip is let go
    if (s.gripDown[0] && !st.window && !st.diorama && !flat && !s_special.load() && moveStick != nullptr) {
        const float y = moveStick->y;
        *moveStick = {0.0f, 0.0f};
        if (std::fabs(y) > 0.25f) {
            if (!s.stickCam) {
                s.stickCam = true;
                xrlog("grip: the left stick moves the screen's game camera");
            }
            const int hz = activeRefresh(st);
            const float dt = hz > 0 ? 1.0f / float(hz) : 1.0f / 72.0f;
            const float before = st.screenCamDepth;
            const float speed = (std::fabs(y) - 0.25f) / 0.75f * (y > 0.0f ? 1.0f : -1.0f);
            st.screenCamDepth = clampf(st.screenCamDepth + speed * dt, -kScreenCamMax, kScreenCamMax);
            if (std::floor(before / 0.25f + 0.5f) != std::floor(st.screenCamDepth / 0.25f + 0.5f)) {
                pointerHaptic(0, 0.15f);
                pointerHaptic(1, 0.15f);
            }
            s.sizeShownUntil = SDL_GetTicks() + 1500;
            s.labelWhat = 6;
            publishSettings();
        }
    }
    if (!held && s.stickCam) {
        char v[32];
        snprintf(v, sizeof v, "%.2f", st.screenCamDepth);
        wq_xr_set("screen_cam_depth", v);
        s.stickCam = false;
    }
    if (!held && s.stickScale) {
        char v[32];
        if (s.stickScale == 1) {
            snprintf(v, sizeof v, "%.1f", st.tableSpan);
            wq_xr_set("bubble_span", v);
        } else if (s.stickScale == 8) {
            snprintf(v, sizeof v, "%.2f", st.immersiveLink);
            wq_xr_set("immersive_link", v);
        } else if (s.stickScale == 2) {
            snprintf(v, sizeof v, "%.2f", st.windowScale);
            wq_xr_set("window_scale", v);
        } else if (s.stickScale == 3) {
            snprintf(v, sizeof v, "%.2f", st.ambientScale);
            wq_xr_set("ambient_scale", v);
        } else {
            snprintf(v, sizeof v, s.stickBow ? "%.3f" : "%.2f", s.stickBow ? st.bowStereoStrength : st.screenScale);
            wq_xr_set(s.stickBow ? "bow_stereo_strength" : "screen_scale", v);
        }
        s.stickScale = 0;
    }
    // what the mode shows: the hands that hold no panel
    const int hands = (s.gripDown[0] && !s.grabbed[0] ? 1 : 0) | (s.gripDown[1] && !s.grabbed[1] ? 2 : 0);
    if (hands != s.dragHands) {
        // both hands with neither ray on the screen (or the window): they size the ambience instead
        bool sizing = false;
        if (hands == 3 && !diorama && ambient && !ambientHeld) {
            const XrPosef frame = window ? windowPose(st) : screenPose(st);
            const float w = (window ? st.windowWidth : st.width) * 1.2f;  // a little beyond its edges
            const XrExtent2Df size{w, w * 9.0f / 16.0f};
            bool on = false;
            for (int h = 0; h < 2; h++) {
                XrVector3f o, d;
                float t = 0.0f;
                on = on || (aimRay(h, &o, &d) && rayQuad(o, d, frame, size, &t));
            }
            sizing = !on;
        }
        if (s.dragAmbient && !sizing) saveAmbient();
        if (sizing && !s.dragAmbient) xrlog("grip: both hands on the ambience (its size)");
        s.dragAmbient = sizing;
        if (s.dragHands && !hands && !s.dragAmbient)
            ambientHeld && !s.aimScreen ? saveAmbient() : window ? saveWindow() : diorama ? saveModel() : saveScreen();
        // with ambient_move (1.1.2): the screen when a hand's ray is on it as the grips close, else the
        // ambience; what was held before is saved when that changes with a grip still held
        const bool aim = ambientHeld && hands && aimOnScreen();
        if (ambientHeld && s.dragHands && hands && aim != s.aimScreen)
            s.aimScreen ? (window ? saveWindow() : saveScreen()) : saveAmbient();
        s.aimScreen = aim;
        const bool ambienceHeld = ambientHeld && !s.aimScreen;
        if (hands)
            xrlog("grip: %s", ambienceHeld ? (hands == 3 ? "both hands on the ambience" : "moving the ambience")
                              : window ? (hands == 3 ? "both hands on the window" : "moving the window")
                              : !diorama ? (hands == 3 ? "both hands on the screen" : "moving the screen")
                              : hands == 3 ? "both hands on the model" : "moving the model");
        s.dragHands = hands;
        s.dragging = false;  // starts again from the hands as they are
    }
    if (!hands) {
        s.clickWas = click;
        return;
    }
    XrVector3f at;
    float heading, span = 0.0f;
    if (hands == 3) {
        const XrVector3f a = loc[0].pose.position, b = loc[1].pose.position;
        at = vscale(vadd(a, b), 0.5f);
        const XrVector3f v = vsub(b, a);
        heading = std::atan2(v.z, v.x);  // the hands' line turned right: the same sign as a hand's heading
        span = std::sqrt(vdot(v, v));
    } else {
        const XrPosef& pose = loc[hands == 1 ? 0 : 1].pose;
        at = pose.position;
        heading = headingOf(pose.orientation);
    }
    // the size's label while both hands scale (the stick's takes it over while it scales)
    auto sizeLabel = [&]() {
        s.sizeShownUntil = SDL_GetTicks() + 1500;
        s.labelWhat = 0;
    };
    if (s.dragAmbient) {
        // the ambience sized by both hands, apart and together (Tamaño del ambiente, saved when let go)
        if (!s.dragging) {
            s.dragging = true;
            s.dragSpan = span;
            s.dragSize = s.tickSize = st.ambientScale;
        }
        if (s.dragSpan > 0.05f) {
            st.ambientScale = clampf(s.dragSize * span / s.dragSpan, 0.1f, 10.0f);
            if (std::fabs(st.ambientScale / s.tickSize - 1.0f) >= 0.1f) {
                s.tickSize = st.ambientScale;
                pointerHaptic(0, 0.25f);
                pointerHaptic(1, 0.25f);
            }
        }
        publishSettings();
        s.clickWas = click;
        return;
    }
    if (window && !(ambientHeld && !s.aimScreen)) {
        // the window: one hand moves it and turns it about the vertical (the right stick's click while
        // holding puts it back), both hands also change its width
        if (!s.dragging) {
            s.dragging = true;
            s.dragHand = at;
            s.dragHandYaw = heading;
            s.dragX = st.windowX;
            s.dragHeight = st.windowHeight;
            s.dragDistance = st.windowDistance;
            s.dragYaw = st.windowYaw;
            s.dragSpan = span;
            s.dragSize = s.tickSize = st.windowWidth;
        }
        if (hands != 3 && click && !s.clickWas) {
            const Settings defaults;
            st.windowX = defaults.windowX;
            st.windowHeight = defaults.windowHeight;
            st.windowDistance = defaults.windowDistance;
            st.windowYaw = defaults.windowYaw;
            s.dragging = false;
            xrlog("grip: the window back in its place");
        } else {
            st.windowX = s.dragX + (at.x - s.dragHand.x);
            st.windowHeight = s.dragHeight + (at.y - s.dragHand.y);
            st.windowDistance = std::max(0.3f, s.dragDistance - (at.z - s.dragHand.z));
            st.windowYaw = s.dragYaw - wrapPi(heading - s.dragHandYaw) * 57.2957795f;
            if (hands == 3 && s.dragSpan > 0.05f) {
                st.windowWidth = clampf(s.dragSize * span / s.dragSpan, 0.3f, kWindowMaxWidth);
                if (std::fabs(st.windowWidth / s.tickSize - 1.0f) >= 0.1f) {
                    s.tickSize = st.windowWidth;
                    pointerHaptic(0, 0.25f);
                    pointerHaptic(1, 0.25f);
                }
                sizeLabel();
            }
        }
        publishSettings();
        s.clickWas = click;
        return;
    }
    if (ambientHeld && !s.aimScreen) {
        // the giant screen's ambience (ambient_move): as the screen, one hand moves it and turns it, both
        // also size it, the right stick's click puts it back (the grips closed with no ray on the screen,
        // 1.1.2; else the screen itself, below)
        if (!s.dragging) {
            s.dragging = true;
            s.dragHand = at;
            s.dragHandYaw = heading;
            s.dragX = st.ambientX;
            s.dragHeight = st.ambientY;
            s.dragDistance = st.ambientZ;
            s.dragYaw = st.ambientYaw;
            s.dragSpan = span;
            s.dragSize = s.tickSize = st.ambientScale;
        }
        if (hands != 3 && click && !s.clickWas) {
            st.ambientX = st.ambientY = st.ambientZ = st.ambientYaw = 0.0f;
            st.ambientScale = 1.0f;
            s.dragging = false;
            xrlog("grip: the ambience back in its place");
        } else {
            st.ambientX = clampf(s.dragX + (at.x - s.dragHand.x), -10.0f, 10.0f);
            st.ambientY = clampf(s.dragHeight + (at.y - s.dragHand.y), -10.0f, 10.0f);
            st.ambientZ = clampf(s.dragDistance + (at.z - s.dragHand.z), -10.0f, 10.0f);
            st.ambientYaw = s.dragYaw - wrapPi(heading - s.dragHandYaw) * 57.2957795f;
            if (hands == 3 && s.dragSpan > 0.05f) {
                st.ambientScale = clampf(s.dragSize * span / s.dragSpan, 0.1f, 10.0f);
                if (std::fabs(st.ambientScale / s.tickSize - 1.0f) >= 0.1f) {
                    s.tickSize = st.ambientScale;
                    pointerHaptic(0, 0.25f);
                    pointerHaptic(1, 0.25f);
                }
            }
        }
        publishSettings();
        s.clickWas = click;
        return;
    }
    if (!diorama) {
        // the giant screen, as the window: one hand moves it and turns it about the vertical (the
        // right stick's click while holding puts it back), both hands also change its width
        if (!s.dragging) {
            s.dragging = true;
            s.dragHand = at;
            s.dragHandYaw = heading;
            s.dragX = st.screenX;
            s.dragHeight = st.height;
            s.dragDistance = st.distance;
            s.dragYaw = st.screenYaw;
            s.dragSpan = span;
            s.dragSize = s.tickSize = st.width;
        }
        if (hands != 3 && click && !s.clickWas) {
            const Settings defaults;
            st.screenX = defaults.screenX;
            st.height = defaults.height;
            st.distance = defaults.distance;
            st.screenYaw = defaults.screenYaw;
            if (s_bowScreen.load()) {
                char v[32];
                st.bowStereoStrength = defaults.bowStereoStrength;
                snprintf(v, sizeof v, "%.3f", st.bowStereoStrength);
                wq_xr_set("bow_stereo_strength", v);
            } else {
                st.screenScale = defaults.screenScale;
            }
            s.dragging = false;
            xrlog("grip: the screen back in its place (and its world's scale)");
        } else {
            st.screenX = clampf(s.dragX + (at.x - s.dragHand.x), -10.0f, 10.0f);
            st.height = clampf(s.dragHeight + (at.y - s.dragHand.y), -10.0f, 10.0f);
            st.distance = clampf(s.dragDistance - (at.z - s.dragHand.z), 0.5f, 30.0f);
            st.screenYaw = s.dragYaw - wrapPi(heading - s.dragHandYaw) * 57.2957795f;
            if (hands == 3 && s.dragSpan > 0.05f) {
                st.width = clampf(s.dragSize * span / s.dragSpan, 0.5f, 40.0f);
                if (std::fabs(st.width / s.tickSize - 1.0f) >= 0.1f) {
                    s.tickSize = st.width;
                    pointerHaptic(0, 0.25f);
                    pointerHaptic(1, 0.25f);
                }
                sizeLabel();
            }
        }
        publishSettings();
        s.clickWas = click;
        return;
    }
    if (!s.dragging) {
        s.dragging = true;
        s.dragHand = at;
        s.dragHandYaw = heading;
        s.dragX = st.tableX;
        s.dragHeight = st.tableHeight;
        s.dragDistance = st.tableDistance;
        s.dragYaw = st.tableYaw;
        s.dragSpan = span;
        s.dragSize = s.tickSize = st.tableWidth;
    }
    if (hands != 3 && click && !s.clickWas) {
        const Settings defaults;
        st.tableX = defaults.tableX;
        st.tableHeight = defaults.tableHeight;
        st.tableDistance = defaults.tableDistance;
        st.tableYaw = defaults.tableYaw;
        // 1.5: its size and its world's scale too (bubble_size, bubble_span), saved at once
        st.tableWidth = defaults.tableWidth;
        st.tableSpan = resetSpan(s.settings.perfPreset);
        s.dragging = false;
        saveModel();
        char v[32];
        snprintf(v, sizeof v, "%.1f", st.tableSpan);
        wq_xr_set("bubble_span", v);
        xrlog("grip: the model back in its place, its size and its world's scale");
    } else {
        st.tableX = s.dragX + (at.x - s.dragHand.x);
        st.tableHeight = s.dragHeight - (at.y - s.dragHand.y);
        // (1.5: up to 5 m, as xr.ini's bubble_distance)
        st.tableDistance = clampf(s.dragDistance - (at.z - s.dragHand.z), 0.2f, 5.0f);
        st.tableYaw = s.dragYaw - wrapPi(heading - s.dragHandYaw) * 57.2957795f;
        if (hands == 3 && s.dragSpan > 0.05f) {
            st.tableWidth = clampf(s.dragSize * span / s.dragSpan, 0.4f, 3.0f);
            if (std::fabs(st.tableWidth / s.tickSize - 1.0f) >= 0.1f) {
                s.tickSize = st.tableWidth;
                pointerHaptic(0, 0.25f);
                pointerHaptic(1, 0.25f);
            }
            sizeLabel();
        }
    }
    publishSettings();
    s.clickWas = click;
}

// The head now: its position and its heading on the ground (a unit vector)
void headHeading(XrVector3f* pos, XrVector3f* f) {
    WqXrHead head{};
    {
        std::lock_guard lock{s_shared};
        head = s_heads[(s_nextTag - 1) % kHeadHistory].head;
    }
    const XrQuaternionf q{head.rot[0], head.rot[1], head.rot[2], head.rot[3]};
    XrVector3f v = qrot(q, {0, 0, -1});
    v.y = 0.0f;
    *f = vnorm(v);
    *pos = {head.pos[0], head.pos[1], head.pos[2]};
}

// The settings panel at `at`, turned to face the head
XrPosef panelFacing(XrVector3f at, XrVector3f head) {
    XrVector3f f = vsub(at, head);
    f.y = 0.0f;
    if (f.x * f.x + f.z * f.z < 1e-6f) f = {0.0f, 0.0f, -1.0f};
    f = vnorm(f);
    const float yaw = std::atan2(-f.x, -f.z);
    XrPosef pose;
    pose.orientation = {0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
    pose.position = at;
    return pose;
}

// The settings panel opens where panel_offset puts it from the eyes (0.9 m ahead, a little below them,
// unless a grip moved it), facing them.
void togglePanel() {
    if (!s.panelReady) return;
    if (wqp::isOpen()) {
        wqp::close();
        return;
    }
    XrVector3f head, f;
    headHeading(&head, &f);
    const XrVector3f right{-f.z, 0.0f, f.x};
    const float* o = s.settings.panelOffset;
    const XrVector3f at{head.x + right.x * o[0] - f.x * o[2], head.y + o[1], head.z + right.z * o[0] - f.z * o[2]};
    wqp::open(panelFacing(at, head));
    // a grip held as it opens does not take it (updatePanelGrab: only a new press does)
    s.panelGrip[0] = s.panelGrip[1] = true;
    s.panelGrabHand = -1;
}

// The settings panel's grips (1.0.5): either hand's grip takes it, wherever the hand is, and it follows
// the hand, turned to face the head; let go, its place from the eyes is saved (panel_offset)
void updatePanelGrab(float gripL, float gripR) {
    const XrSpace spaces[2] = {s.handSpaceL, s.handSpace};
    const float g[2] = {gripL, gripR};
    for (int h = 0; h < 2; h++) {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        const bool valid = spaces[h] && XR_SUCCEEDED(xrLocateSpace(spaces[h], s.space, s.frame.predictedDisplayTime, &loc)) &&
                           (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
        const bool down = valid && g[h] > (s.panelGrip[h] ? 0.4f : 0.6f);
        if (down && !s.panelGrip[h] && s.panelGrabHand < 0) {
            s.panelGrabHand = h;
            s.panelGrabAt = loc.pose.position;
            s.panelGrabFrom = wqp::pose().position;
            pointerHaptic(h, 0.3f);
            xrlog("grip: moving the settings panel");
        }
        if (s.panelGrabHand == h && !down) {
            XrVector3f head, f;
            headHeading(&head, &f);
            const XrVector3f d = vsub(wqp::pose().position, head);
            const XrVector3f right{-f.z, 0.0f, f.x};
            char v[64];
            snprintf(v, sizeof v, "%.3f,%.3f,%.3f", d.x * right.x + d.z * right.z, d.y, -(d.x * f.x + d.z * f.z));
            wq_xr_set("panel_offset", v);
            s.panelGrabHand = -1;
        }
        s.panelGrip[h] = down;
        if (s.panelGrabHand == h && valid) {
            const XrVector3f at = vadd(s.panelGrabFrom, vsub(loc.pose.position, s.panelGrabAt));
            wqp::setPose(panelFacing(at, latestHeadPos()));
        }
    }
}

// The panel's host (wq_panel.h): xr.ini's settings.
std::string hostGet(const char* key) { return settingValue(s.settings, key); }
void hostSet(const char* key, const char* value) {
    if (!strcmp(key, "mode") && !strcmp(value, "pantalla")) s.settings.stereo = false;  // (wq_xr_set writes it)
    applySetting(s.settings, key, value);  // shown at once; the file is read again next frame
    publishSettings();
    wq_xr_set(key, value);
}
// The model, the window and the giant screen (its width stays) where the defaults put them, through
// `set`: the panel's hostSet (applied at once) or wq_xr_set (the options menu's: wq_xr_reset_position)
void resetPositions(void (*set)(const char*, const char*)) {
    const Settings defaults;
    int preset;
    {
        std::lock_guard lock{s_shared};
        preset = s_sharedSettings.perfPreset;
    }
    char v[32];
    snprintf(v, sizeof v, "%g", defaults.tableX);
    set("bubble_x", v);
    snprintf(v, sizeof v, "%g", defaults.tableHeight);
    set("bubble_height", v);
    snprintf(v, sizeof v, "%g", defaults.tableDistance);
    set("bubble_distance", v);
    snprintf(v, sizeof v, "%g", defaults.tableYaw);
    set("bubble_yaw", v);
    // 1.5: the model's size and its world's scale too (a grip resting while the stick turned the camera
    // could leave the world all but gone)
    snprintf(v, sizeof v, "%g", defaults.tableWidth);
    set("bubble_size", v);
    snprintf(v, sizeof v, "%g", resetSpan(preset));
    set("bubble_span", v);
    // and the window
    snprintf(v, sizeof v, "%g", defaults.windowX);
    set("window_x", v);
    snprintf(v, sizeof v, "%g", defaults.windowHeight);
    set("window_height", v);
    snprintf(v, sizeof v, "%g", defaults.windowDistance);
    set("window_distance", v);
    snprintf(v, sizeof v, "%g", defaults.windowYaw);
    set("window_yaw", v);
    // and the giant screen
    snprintf(v, sizeof v, "%g", defaults.screenX);
    set("screen_x", v);
    snprintf(v, sizeof v, "%g", defaults.height);
    set("height", v);
    snprintf(v, sizeof v, "%g", defaults.distance);
    set("distance", v);
    snprintf(v, sizeof v, "%g", defaults.screenYaw);
    set("screen_yaw", v);
    snprintf(v, sizeof v, "%g", defaults.screenScale);
    set("screen_scale", v);  // 1.1.8: the screen's world scale too
}
void hostResetPosition() { resetPositions(hostSet); }
void hostResetPanels() {
    const Settings defaults;
    char v[64];
    snprintf(v, sizeof v, "%.3f,%.3f,%.3f,%.1f", defaults.hudPose[0], defaults.hudPose[1], defaults.hudPose[2],
             defaults.hudPose[3]);
    hostSet("hud_pose", v);
    hostSet("dialogue_offset", "0,0,0");
    hostSet("window_hud_pose", "0,0,0,0");  // the window's HUD too (1.1.4)
    hostSet("window_hud_scale", "1");
}

// The Acerca de tab (wq_panel.cpp): the APK's version and the update, both WakerQuestActivity's (Java,
// Updater.java: GitHub's releases, the APK's download and the system's installer, each on a thread of its
// own and only when the panel asks). On the layer's thread, attached to the VM (threadMain).
std::string activityString(const char* method) {
    JNIEnv* env = nullptr;
    if (!s.vm || !s.activity || s.vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK || !env) return std::string();
    jclass cls = env->GetObjectClass(s.activity);
    const jmethodID m = env->GetMethodID(cls, method, "()Ljava/lang/String;");
    env->DeleteLocalRef(cls);
    if (!m) {
        env->ExceptionClear();
        return std::string();
    }
    jstring js = (jstring)env->CallObjectMethod(s.activity, m);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return std::string();
    }
    std::string out;
    if (js) {
        if (const char* c = env->GetStringUTFChars(js, nullptr)) {
            out = c;
            env->ReleaseStringUTFChars(js, c);
        }
        env->DeleteLocalRef(js);
    }
    return out;
}
std::string hostInfo(const char* key) {
    if (!strcmp(key, "version")) {
        static std::string version;
        if (version.empty()) version = activityString("versionName");
        return version;
    }
    if (!strcmp(key, "update")) {
        // the check's state, asked at most every quarter second ("" none yet, "busy", "latest", "new" or
        // "error" with its versions or message after tabs, WakerQuestActivity.updateStatus)
        static std::string status;
        static uint64_t askedMs = 0;
        const uint64_t now = SDL_GetTicks();
        if (askedMs == 0 || now - askedMs >= 250) {
            askedMs = now;
            std::string st = activityString("updateStatus");
            if (st != status && !st.empty()) {
                std::string shown = st;
                for (char& c : shown)
                    if (c == '\t') c = ' ';
                xrlog("update check: %s", shown.c_str());
            }
            status = st;
        }
        return status;
    }
    return std::string();
}
void hostUpdateStep(const char* step) {
    JNIEnv* env = nullptr;
    if (!s.vm || !s.activity || s.vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK || !env) return;
    const char* method = !strcmp(step, "download") ? "downloadUpdate"
                         : !strcmp(step, "install") ? "installUpdate"
                                                     : "checkForUpdate";
    if (!strcmp(step, "install")) {
        // the installer replaces this APK and ends the process: xr.ini on the disk first (it is written at
        // every change, wq_xr_set; here only flushed to the storage)
        const int fd = open(s.settingsPath, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            fsync(fd);
            close(fd);
        }
        xrlog("update: xr.ini flushed before the installer");
    }
    jclass cls = env->GetObjectClass(s.activity);
    const jmethodID m = env->GetMethodID(cls, method, "()V");
    env->DeleteLocalRef(cls);
    if (!m) {
        env->ExceptionClear();
        xrlog("update: %s not in this APK", method);
        return;
    }
    env->CallVoidMethod(s.activity, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    xrlog("update: %s asked (GitHub, Trastorillo/wakerquest)", step);
}

// ---- Head poses (the diorama) ----------------------------------------------------------------------

// The eyes where the runtime predicts them for this frame: the midpoint, the head's orientation, the
// distance between them and one frustum that holds both eyes' (with a margin for the head turning
// before a frame drawn now is shown; the compositor reprojects the rest), under a new tag.
void locateHead() {
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = s.frame.predictedDisplayTime;
    li.space = s.space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(s.session, &li, &vs, 2, &n, views)) || n != 2) return;
    if (!(vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        return;
    HeadSnap h;
    const XrVector3f& a = views[0].pose.position;
    const XrVector3f& b = views[1].pose.position;
    h.head.pos[0] = 0.5f * (a.x + b.x);
    h.head.pos[1] = 0.5f * (a.y + b.y);
    h.head.pos[2] = 0.5f * (a.z + b.z);
    const XrQuaternionf& q = views[0].pose.orientation;
    h.head.rot[0] = q.x;
    h.head.rot[1] = q.y;
    h.head.rot[2] = q.z;
    h.head.rot[3] = q.w;
    const float d = std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
    h.head.ipd = d > 0.04f && d < 0.09f ? d : 0.063f;
    const float margin = 1.12f;
    h.head.tanLeft = std::min(std::tan(views[0].fov.angleLeft), std::tan(views[1].fov.angleLeft)) * margin;
    h.head.tanRight = std::max(std::tan(views[0].fov.angleRight), std::tan(views[1].fov.angleRight)) * margin;
    h.head.tanDown = std::min(std::tan(views[0].fov.angleDown), std::tan(views[1].fov.angleDown)) * margin;
    h.head.tanUp = std::max(std::tan(views[0].fov.angleUp), std::tan(views[1].fov.angleUp)) * margin;
    if (h.head.tanUp - h.head.tanDown > 1e-3f)
        s_headAspect.store((h.head.tanRight - h.head.tanLeft) / (h.head.tanUp - h.head.tanDown), std::memory_order_relaxed);
    h.eyes[0] = views[0].pose;
    h.eyes[1] = views[1].pose;
    h.head.floorValid = false;
    if (s.stageSpace != XR_NULL_HANDLE) {
        XrSpaceLocation sl{XR_TYPE_SPACE_LOCATION};
        if (XR_SUCCEEDED(xrLocateSpace(s.stageSpace, s.space, s.frame.predictedDisplayTime, &sl)) &&
            (sl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
            h.head.floorValid = true;
            h.head.floorY = sl.pose.position.y;
        }
    }
    std::lock_guard lock{s_shared};
    h.head.tag = s_nextTag++;
    if (s_nextTag == 0) s_nextTag = 1;
    s_heads[h.head.tag % kHeadHistory] = h;
}

// The pose a diorama frame was drawn for (the newest if that one is gone).
bool headForTag(uint32_t tag, HeadSnap& out) {
    std::lock_guard lock{s_shared};
    const HeadSnap& h = s_heads[tag % kHeadHistory];
    if (tag != 0 && h.head.tag == tag) {
        out = h;
        return true;
    }
    const HeadSnap& latest = s_heads[(s_nextTag - 1) % kHeadHistory];
    if (latest.head.tag == 0) return false;
    out = latest;
    return true;
}

// ---- Frames --------------------------------------------------------------------------------------

// The HUD's height for a panel `w` wide (2.5): the game draws its 2D for the window's shape whatever the buffer's
// (eye_aspect narrows it in the immersive mode and the model), so a panel keeps the window's shape when the buffer
// is narrower than that; else the buffer's eye, as before
float hudHeight(float w, int32_t eyeW) {
    const float px = float(s.screenH) / float(std::max(eyeW, 1));
    const float wa = s_windowAspect.load(std::memory_order_relaxed);
    if (wa > 0.0f && std::fabs(1.0f / px - wa) > 0.02f * wa) return w / wa;
    return w * px;
}

// Whether a sync file has signaled (Aurora's GPU is done with the frame), without waiting.
// 2.5: the copy's timer (s.copyQueries): begin a query when one is free
bool copyTimerBegin() {
    if (!s.copyTimerChecked) {
        s.copyTimerChecked = true;
        const char* exts = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        s.copyTimer = exts != nullptr && strstr(exts, "GL_EXT_disjoint_timer_query") != nullptr;
        if (s.copyTimer) glGenQueries(4, s.copyQueries);
    }
    if (!s.copyTimer) return false;
    // the oldest ones, done: read
    while (s.copyQueryRead != s.copyQueryNext) {
        const uint32_t i = s.copyQueryRead % 4;
        GLuint avail = 0;
        glGetQueryObjectuiv(s.copyQueries[i], GL_QUERY_RESULT_AVAILABLE, &avail);
        if (!avail) break;
        GLuint ns = 0;
        glGetQueryObjectuiv(s.copyQueries[i], GL_QUERY_RESULT, &ns);
        GLint disjoint = 0;
        glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
        if (!disjoint) {
            const int k = s.copyQueryCaptured[i] ? 1 : 0;
            s.copyMsAll[k] += double(ns) / 1e6;
            s.copyCount[k]++;
        }
        s.copyQueryRead++;
    }
    if (s.copyQueryNext - s.copyQueryRead >= 4) return false;  // all in flight: this one not timed
    glBeginQuery(GL_TIME_ELAPSED_EXT, s.copyQueries[s.copyQueryNext % 4]);
    return true;
}

void copyTimerEnd(bool captured) {
    glEndQuery(GL_TIME_ELAPSED_EXT);
    s.copyQueryCaptured[s.copyQueryNext % 4] = captured;
    s.copyQueryNext++;
}

void copyTimerLog() {
    if (!s.copyTimer || s.copyCount[0] + s.copyCount[1] == 0) return;
    xrlog("the copy from Aurora: GPU %.2f ms the whole frame (%u), %.2f ms the eyes to the reprojection and the HUD "
          "alone to the screen (%u)",
          s.copyCount[0] ? s.copyMsAll[0] / s.copyCount[0] : 0.0, s.copyCount[0],
          s.copyCount[1] ? s.copyMsAll[1] / s.copyCount[1] : 0.0, s.copyCount[1]);
    s.copyMsAll[0] = s.copyMsAll[1] = 0.0;
    s.copyCount[0] = s.copyCount[1] = 0;
}

bool fenceSignaled(int fd) {
    if (fd < 0) return true;
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) > 0;
}

// The newest Aurora frame into the screen's swapchain. True while the swapchain holds a picture.
// 1.1.1: never waits for Aurora's GPU. A frame taken while its rendering still runs is held (its buffer
// stays Aurora's "reading" one) and copied at the first headset frame after its fence signals; until
// then the swapchain keeps the last picture. The copy used to wait on the GPU for the fence: under a
// heavy scene (80-90 ms of GPU a frame) every headset frame queued behind Aurora's, so the layer's own
// loop (the head poses the game draws with, the controllers, the panels) ran at 10-15 Hz and the
// compositor saw nearly every frame late (VrApi Stale ~73/s), each picture shown with a head pose
// from 100+ ms before and Aurora's frames replaced before they were taken ("skipped").
bool copyNewestFrame() {
    if (s.pendingRead != EGL_NO_SYNC_KHR) {
        // the last copy: Aurora may write that buffer again once it has run (no wait: next frame else)
        const EGLint r = s.clientWaitSync(s.display, s.pendingRead, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, 0);
        if (r == EGL_TIMEOUT_EXPIRED_KHR) return s.haveScreen;
        s.destroySync(s.display, s.pendingRead);
        s.pendingRead = EGL_NO_SYNC_KHR;
        aurora_xr_present_done();
    }
    if (!s.held) {
        if (!aurora_xr_present_take(&s.heldFrame)) return s.haveScreen;
        // our own reference while it is held: a size change makes Aurora drop its slots (and their
        // buffers) whatever it hands out; released once the copy is submitted (textureFor and the
        // EGL image hold theirs)
        AHardwareBuffer_acquire(s.heldFrame.buffer);
        // the eyes' depth (Aurora patch 0042; only while reprojection asks for it): the same, released with it
        if (s.heldFrame.depth != nullptr) AHardwareBuffer_acquire(s.heldFrame.depth);
        s.held = true;
        s.heldSinceNs = monotonicNs();
        setGateFd(s.heldFrame.syncFd);  // 2.5 (gpu_gate)
    }
    // (the eyes' depth's too, Aurora patch 0042: -1 without it, signaled at once)
    if (!fenceSignaled(s.heldFrame.syncFd) || !fenceSignaled(s.heldFrame.depthSyncFd)) {
        s.framesHeld++;
        return s.haveScreen;  // still rendering: the last picture meanwhile
    }
    AuroraXrFrame f = s.heldFrame;
    s.held = false;
    setGateFd(-1);  // 2.5 (gpu_gate): done
    s.heldWaitNs += monotonicNs() - s.heldSinceNs;
    if (s.lastSerial != 0 && f.serial > s.lastSerial + 1) s.skipped += f.serial - s.lastSerial - 1;
    s_framesLost.store(s.skipped, std::memory_order_relaxed);
    s.lastSerial = f.serial;
    if (f.syncFd < 0) s.framesWithoutFence++;
    if (f.syncFd >= 0) {
        // the GPU waits for Aurora's rendering of the frame; EGL owns the file from here
        const EGLint attr[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, f.syncFd, EGL_NONE};
        EGLSyncKHR fence = s.createSync(s.display, EGL_SYNC_NATIVE_FENCE_ANDROID, attr);
        if (fence != EGL_NO_SYNC_KHR) {
            s.waitSync(s.display, fence, 0);
            s.destroySync(s.display, fence);
        } else {
            close(f.syncFd);
            glFinish();
        }
    }
    // reprojection (wq_reproj.cpp): a diorama frame with both eyes and their depth (Aurora patch 0042) keeps them;
    // the depth's sync file waited for as the colour's (the same submit wrote both). Without it, nothing of this.
    const bool reprojFrame = f.depth != nullptr && wqr::mode() > 0 && f.diorama && f.sideBySide && f.stereo && f.hud;
    if (f.depthSyncFd >= 0) {
        if (reprojFrame) {
            const EGLint attr[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, f.depthSyncFd, EGL_NONE};
            EGLSyncKHR fence = s.createSync(s.display, EGL_SYNC_NATIVE_FENCE_ANDROID, attr);
            if (fence != EGL_NO_SYNC_KHR) {
                s.waitSync(s.display, fence, 0);
                s.destroySync(s.display, fence);
            } else {
                close(f.depthSyncFd);
                glFinish();
            }
        } else {
            close(f.depthSyncFd);
        }
    }
    bool reprojCaptured = false;
    const GLuint tex = textureFor(f.buffer);
    bool copied = false;
    // 2.5: the eyes' pose for this frame's tag, known before the copy: a frame reprojection will show (its eyes
    // into the reprojection's copy) has only its HUD and ambience copied into the screen swapchain
    HeadSnap h;
    const bool known = reprojFrame && headForTag(f.tag, h) && h.head.tag == f.tag;
    if (tex && ensureSwapchain(f.width, f.height)) {
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        if (ok(xrAcquireSwapchainImage(s.swapchain, &acq, &idx), "xrAcquireSwapchainImage") &&
            ok(xrWaitSwapchainImage(s.swapchain, &wait), "xrWaitSwapchainImage")) {
            const bool timing = copyTimerBegin();
            glDisable(GL_BLEND);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glDisable(GL_SCISSOR_TEST);
            glUseProgram(s.copyProg);
            glUniform1i(s.copyULinear, s.srgb ? 1 : 0);
            glUniform1i(s.copyUAlpha, f.hud ? 1 : f.ambient ? (f.sideBySide ? 3 : 2) : 0);
            // left | right | HUD, then the window's ambience's two eyes
            if (f.ambient && f.hud) glUniform2f(s.copyUHud, 0.4f, 0.6f);
            else glUniform2f(s.copyUHud, 0.6667f, 2.0f);
            glUniform2f(s.copyUFlat, 0.0f, 0.06f);  // (the copy shader's flat edges: unused since 1.1.9)
            const uint32_t parts = (f.hud ? 3 : 2) + (f.ambient ? 2 : 0);
            if (known) {
                // the eyes (the buffer's first two parts) into the reprojection's own copy, with the copy's program
                // and uniforms; then the depth, texel for texel
                if (wqr::beginColor(f.width, f.height, f.width / parts, s.srgb)) {
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, tex);  // (beginColor may have bound its own while making it)
                    glDrawArrays(GL_TRIANGLES, 0, 3);
                    wqr::captureDepth(f.depth, f.depthWidth, f.depthHeight);
                    reprojCaptured = true;
                }
                glUseProgram(s.copyProg);  // (as it was, whatever the capture bound)
            }
            glBindFramebuffer(GL_FRAMEBUFFER, s.fbos[idx]);
            glViewport(0, 0, GLsizei(s.screenW), GLsizei(s.screenH));
            // 2.5: captured, the eyes are the reprojection's: the swapchain gets the HUD and the ambience alone (the
            // columns after the eyes), a third of the copy where it was all of it and the eyes again
            const GLint eyesEnd = reprojCaptured ? GLint(2 * (s.screenW / parts)) : 0;
            if (eyesEnd > 0) {
                glEnable(GL_SCISSOR_TEST);
                glScissor(eyesEnd, 0, GLsizei(s.screenW) - eyesEnd, GLsizei(s.screenH));
            }
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glDisable(GL_SCISSOR_TEST);
            s.eyesInScreen = !reprojCaptured;
            if (timing) copyTimerEnd(reprojCaptured);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(s.swapchain, &rel);
            copied = true;
        }
    }
    s.pendingRead = s.createSync(s.display, EGL_SYNC_FENCE_KHR, nullptr);
    glFlush();
    AHardwareBuffer_release(f.buffer);  // the hold's reference (above)
    if (f.depth != nullptr) AHardwareBuffer_release(f.depth);  // (the depth's too)
    if (s.pendingRead == EGL_NO_SYNC_KHR) {
        glFinish();
        aurora_xr_present_done();
    }
    if (copied) {
        if (f.stereo != s.stereoFrame || f.sideBySide != s.sideBySide)
            xrlog("picture: %s", f.stereo ? "3D (one eye per half)" : f.sideBySide ? "flat (left half, a menu is open)" : "flat");
        if (f.diorama != s.dioramaFrame) xrlog("picture: %s", f.diorama ? "the diorama" : "the screen");
        s.sideBySide = f.sideBySide;
        s.stereoFrame = f.stereo;
        s.dioramaFrame = f.diorama;
        s.frameTag = f.tag;
        s.hudFrame = f.hud;
        if (f.ambient != s.ambientFrame) xrlog("picture: %s", f.ambient ? "with the room's ambience" : "no ambience");
        s.ambientFrame = f.ambient;
        // reprojection: this frame's eyes and depth kept (or none: it is shown as before), with the eyes' poses and
        // the frustum it was drawn for, taken now (its own tag only: never the newest pose in its place)
        if (wqr::mode() > 0) {
            const bool captured = reprojCaptured && known;
            const XrFovf fov = !captured   ? XrFovf{}
                               : h.fitted ? XrFovf{std::atan(h.fit[0]), std::atan(h.fit[1]), std::atan(h.fit[3]),
                                                 std::atan(h.fit[2])}
                                          : XrFovf{std::atan(h.head.tanLeft), std::atan(h.head.tanRight),
                                                   std::atan(h.head.tanUp), std::atan(h.head.tanDown)};
            wqr::commit(captured, f.tag, captured ? h.eyes : nullptr, fov, captured && h.windowMask ? &h.windowAt : nullptr,
                        h.windowHalf[0], h.windowHalf[1]);
        }
        s.haveScreen = true;
        s_framesShown.store(++s.frames, std::memory_order_relaxed);
        if (s.frames == 1 || s.frames % 600 == 0) {
            xrlog("frame %u from Aurora (serial %u, %ux%u): %u skipped, %u without a fence; %u headset frames "
                  "waited for Aurora's GPU, %.1f ms a frame",
                  s.frames, f.serial, f.width, f.height, s.skipped, s.framesWithoutFence, s.framesHeld,
                  s.frames > 0 ? double(s.heldWaitNs) / 1e6 / double(s.frames) : 0.0);
            copyTimerLog();
            {
                const uint32_t w = s_gateWaits.exchange(0), to = s_gateTimeouts.exchange(0);
                const uint64_t ns = s_gateWaitNs.exchange(0);
                xrlog("gpu_gate: the game waited for the GPU %u times (%.1f ms on average, %u at the limit) in the "
                      "last 600 frames", w, w ? double(ns) / 1e6 / w : 0.0, to);
            }
        }
    }
    return s.haveScreen;
}

// A quad's orientation at `at` turned about the vertical to face the player.
XrQuaternionf facingPlayer(XrVector3f at) {
    const XrVector3f head = latestHeadPos();
    const float yaw = std::atan2(head.x - at.x, head.z - at.z);
    return {0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
}

// ---- 1.6: the eye switch ------------------------------------------------------------------------------
// Over the giant screen or the window, with the room shown (passthrough), a switch that opens and closes the
// roof (roof_open): the game's eye switch (its picture from the player's disc, pc_vr_diorama.cpp), else a
// generic button drawn here. The right hand's ray on it shows the ray and the red dot; its trigger presses it.

constexpr float kEyeSize = 0.25f;     // m across
constexpr float kEyeAbove = 0.2f;     // m from the top edge (with its frame) to its middle
constexpr float kEyeReach = 0.15f;    // m, the sphere around its middle the ray hits
constexpr uint64_t kEyeStepNs = 33333333ull;  // a game frame a step (30 fps), as the game's eye closes

// The generic button's frame k (0 open .. 3 closed: the roof open), w x w, RGBA8: a dark disc in a light ring,
// a dot in the middle that grows into a warm sun, its rays out at the last frame. Not the game's eye.
void genericEyeFrame(int k, int w, std::vector<uint8_t>& out) {
    out.assign(size_t(w) * w * 4, 0);
    const float t = float(k) / 3.0f;
    const float dotR = 0.10f + 0.16f * t;  // the middle's radius (of the half width)
    const float dot[3] = {200.0f + 55.0f * t, 210.0f + 10.0f * t, 225.0f - 145.0f * t};
    for (int y = 0; y < w; y++)
        for (int x = 0; x < w; x++) {
            const float px = (x + 0.5f) / w * 2.0f - 1.0f, py = (y + 0.5f) / w * 2.0f - 1.0f;
            const float r = std::sqrt(px * px + py * py);
            const float aa = 2.0f / w;  // a pixel, for the soft edges
            auto band = [&](float r0, float r1) {
                return clampf((r - r0) / aa + 0.5f, 0.0f, 1.0f) * clampf((r1 - r) / aa + 0.5f, 0.0f, 1.0f);
            };
            float c[3] = {28.0f, 34.0f, 42.0f};
            float a = band(-1.0f, 0.96f) * 0.85f;  // the disc
            const float ring = band(0.80f, 0.92f);
            for (int i = 0; i < 3; i++) c[i] += (235.0f - c[i]) * ring;
            a = std::max(a, ring);
            float in = band(-1.0f, dotR);
            if (k == 3 && r > dotR + 0.06f && r < 0.66f) {  // eight short rays
                const float ang = std::atan2(py, px) * 8.0f / 6.2831853f;
                const float f = std::fabs(ang - std::round(ang));
                in = std::max(in, clampf((0.12f - f) * 20.0f, 0.0f, 1.0f));
            }
            for (int i = 0; i < 3; i++) c[i] += (dot[i] - c[i]) * in;
            a = std::max(a, in);
            uint8_t* o = &out[(size_t(y) * w + x) * 4];
            for (int i = 0; i < 3; i++) o[i] = uint8_t(clampf(c[i], 0.0f, 255.0f));
            o[3] = uint8_t(clampf(a * 255.0f, 0.0f, 255.0f));
        }
}

// The eye's four frames into its swapchain (made again for another size): premultiplied, and the game's cut
// to a soft circle (what is around the eye in its texture, if anything, left out)
void uploadEyeFrames(const std::vector<uint8_t>* frames, int w, int h, bool circle) {
    if (s.eyeSwapchain != XR_NULL_HANDLE && (w != s.eyeTexW || h != s.eyeTexH)) {
        xrDestroySwapchain(s.eyeSwapchain);
        s.eyeSwapchain = XR_NULL_HANDLE;
    }
    if (s.eyeSwapchain == XR_NULL_HANDLE) {
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                        XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        sc.format = s.srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
        sc.sampleCount = 1;
        sc.width = uint32_t(4 * w);
        sc.height = uint32_t(h);
        sc.faceCount = 1;
        sc.arraySize = 1;
        sc.mipCount = 1;
        if (!ok(xrCreateSwapchain(s.session, &sc, &s.eyeSwapchain), "xrCreateSwapchain (eye switch)")) {
            s.eyeSwapchain = XR_NULL_HANDLE;
            return;
        }
        s.eyeTexW = w;
        s.eyeTexH = h;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(s.eyeSwapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageOpenGLESKHR> images(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(s.eyeSwapchain, n, &n, (XrSwapchainImageBaseHeader*)images.data());
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (n == 0 || XR_FAILED(xrAcquireSwapchainImage(s.eyeSwapchain, &acq, &idx))) return;
    if (XR_SUCCEEDED(xrWaitSwapchainImage(s.eyeSwapchain, &wait))) {
        std::vector<uint8_t> px(size_t(w) * h * 4);
        glBindTexture(GL_TEXTURE_2D, images[idx].image);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (int f = 0; f < 4; f++) {
            const uint8_t* src = frames[f].data();
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    // 1.6: the texture's rows come top first, GL's row 0 is the bottom one (wq_panel.cpp too)
                    const size_t i = (size_t(y) * w + x) * 4;
                    const size_t si = (size_t(h - 1 - y) * w + x) * 4;
                    float a = src[si + 3] / 255.0f;
                    if (circle) {
                        const float dx = (x + 0.5f) / w * 2.0f - 1.0f, dy = (y + 0.5f) / h * 2.0f - 1.0f;
                        a *= clampf((1.0f - std::sqrt(dx * dx + dy * dy)) * 0.5f * float(std::min(w, h)) / 1.5f,
                                    0.0f, 1.0f);
                    }
                    for (int c = 0; c < 3; c++) px[i + c] = uint8_t(src[si + c] * a + 0.5f);
                    px[i + 3] = uint8_t(a * 255.0f + 0.5f);
                }
            glTexSubImage2D(GL_TEXTURE_2D, 0, f * w, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(s.eyeSwapchain, &rel);
}

// The eye's picture as it stands: the game's four frames once they all came, else (the first time) the generic one
void ensureEyeTexture() {
    std::vector<uint8_t> frames[4];
    int w = 0, h = 0;
    {
        std::lock_guard lock{s_eyeLock};
        if (s_eyeDirty) {
            bool all = true;
            for (const std::vector<uint8_t>& p : s_eyePixels) all = all && !p.empty();
            if (all) {
                for (int f = 0; f < 4; f++) frames[f] = s_eyePixels[f];
                w = s_eyeW;
                h = s_eyeH;
                s_eyeDirty = false;
            }
        }
    }
    if (w > 0) {
        uploadEyeFrames(frames, w, h, true);
        xrlog("eye switch: the game's eye (%dx%d)", w, h);
    } else if (s.eyeSwapchain == XR_NULL_HANDLE) {
        static bool tried = false;  // (once: a failed swapchain is not asked for every frame)
        if (tried) return;
        tried = true;
        constexpr int kW = 128;
        for (int f = 0; f < 4; f++) genericEyeFrame(f, kW, frames[f]);
        uploadEyeFrames(frames, kW, kW, false);
        xrlog("eye switch: the generic button (the game's eye not given yet)");
    }
}

// Where a ray passes nearest a point: true within `reach`, with the distance along it
bool raySphere(XrVector3f o, XrVector3f d, XrVector3f c, float reach, float* t) {
    const float along = vdot(vsub(c, o), d);
    if (along <= 0.0f) return false;
    const XrVector3f off = vsub(c, vadd(o, vscale(d, along)));
    if (vdot(off, off) > reach * reach) return false;
    *t = along;
    return true;
}

// updatePad, the game's right trigger `r` (the modes where the grips work, no panel nor menu open): the right
// hand's ray on the eye, and its trigger's press toggles roof_open; that trigger is not the game's until let go
void updateEyeSwitch(float* r) {
    s.eyeAimed = false;
    XrVector3f o, d;
    float t = 0.0f;
    if (s.eyeAnchor != 0 && aimRay(1, &o, &d) && raySphere(o, d, s.eyePose.position, kEyeReach, &t)) {
        s.eyeAimed = true;
        s.eyeHit = t;
    }
    const bool down = s.trig[1] > (s.eyeTrigWas ? 0.4f : 0.6f);
    if (down && !s.eyeTrigWas && s.eyeAimed && !s.grabbed[1] && !s.gripDown[1]) {
        s.eyeTrigHold = true;
        const bool open = !s.settings.roofOpen;
        wq_xr_set("roof_open", open ? "1" : "0");  // read again next frame (s_settingsDirty): the eye follows
        s_eyeOpened.store(open);
        s_eyePresses.fetch_add(1);  // the game thread plays the sounds
        pointerHaptic(1, 0.4f);
        xrlog("eye switch: the roof %s", open ? "opens" : "closes");
    }
    s.eyeTrigWas = down;
    if (s.eyeTrigHold && s.trig[1] < 0.2f) s.eyeTrigHold = false;
    if (s.eyeTrigHold || s.eyeAimed) *r = 0.0f;  // aimed at the eye, the trigger is not the game's
}

// runFrame, after the screen or the window: the eye's quad where they put it (`anchor` 0: none this frame), and
// the ray and the red dot while the right hand points at it
int eyeSwitchLayers(int anchor, const XrPosef& at, XrCompositionLayerQuad* out) {
    const Settings& st = s.settings;
    if (st.diorama || st.immersive || wqp::isOpen() || s_menuOpen.load()) anchor = 0;
    s.eyeAnchor = anchor;
    s.eyePose = at;
    if (anchor == 0) {
        s.eyeAimed = false;
        return 0;
    }
    ensureEyeTexture();
    if (s.eyeSwapchain == XR_NULL_HANDLE) return 0;
    // the frame: a step a game frame toward the roof's state (closed eye: the roof open)
    const int want = st.roofOpen ? 3 : 0;
    const uint64_t now = monotonicNs();
    if (s.eyeFrame < 0) s.eyeFrame = want, s.eyeStepNs = now;
    s.eyeTarget = want;
    if (s.eyeFrame != s.eyeTarget && now - s.eyeStepNs >= kEyeStepNs) {
        s.eyeFrame += s.eyeTarget > s.eyeFrame ? 1 : -1;
        s.eyeStepNs = now;
    } else if (s.eyeFrame == s.eyeTarget) {
        s.eyeStepNs = now;
    }
    int layers = 0;
    XrCompositionLayerQuad& q = out[layers++];
    q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = s.space;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = s.eyeSwapchain;
    q.subImage.imageRect = {{s.eyeFrame * s.eyeTexW, 0}, {s.eyeTexW, s.eyeTexH}};
    q.pose = at;
    q.size = {kEyeSize, kEyeSize * float(s.eyeTexH) / float(s.eyeTexW)};
    XrVector3f o, d;
    if (s.eyeAimed && aimRay(1, &o, &d)) {
        ensurePointerTextures();
        if (s.raySwapchain) rayLayer(o, d, s.eyeHit, 0.003f, &out[layers++]);
        if (!s.laserDotSwapchain) s.laserDotSwapchain = makePointerTexture(64, 64, 2);
        if (s.laserDotSwapchain) {
            // on the eye's plane where the ray meets it (else at its nearest to the middle)
            float t = s.eyeHit;
            rayQuad(o, d, at, {2.0f * kEyeReach, 2.0f * kEyeReach}, &t);
            const XrVector3f p = vadd(o, vscale(d, t));
            XrCompositionLayerQuad& dot = out[layers++];
            dot = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            dot.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            dot.space = s.space;
            dot.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            dot.subImage.swapchain = s.laserDotSwapchain;
            dot.subImage.imageRect = {{0, 0}, {64, 64}};
            dot.pose.orientation = at.orientation;
            dot.pose.position = vadd(p, vscale(qrot(at.orientation, {0, 0, 1}), 0.004f));
            const float size = std::max(0.03f, t * 0.025f);
            dot.size = {size, size};
        }
    }
    return layers;
}

// ---- 2.56: the update card ----------------------------------------------------------------------------
// With update_check_start, GitHub is looked at once when the session runs (Updater.check, as the panel's
// button). A newer version: a letter pinned at the top right corner of the giant screen's or the window's frame,
// "Update" on it and the version; the right hand's laser and its trigger on it download it, then install it
// (Android's installer; the save and the settings stay). Drawn here: a sheet of paper and a wax seal, not the
// game's. None in the diorama or the immersive mode (no frame), nor with a panel or the game's menu open.

constexpr float kCardW = 0.30f;  // m across (on a 1 m wide frame: smaller, its share of the frame)
constexpr int kCardTexW = 512, kCardTexH = 340;

XrQuaternionf qmulCard(XrQuaternionf a, XrQuaternionf b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// The update's state as the card shows it: its first field ("new", "download", "ready", ...), and the rest
std::string cardField(const std::string& st, int i) {
    size_t a = 0;
    for (int k = 0; k < i; k++) {
        a = st.find('\t', a);
        if (a == std::string::npos) return std::string();
        a++;
    }
    const size_t b = st.find('\t', a);
    return st.substr(a, b == std::string::npos ? std::string::npos : b - a);
}

bool cardWanted(const std::string& kind) {
    return kind == "new" || kind == "download" || kind == "ready" || kind == "permission" || kind == "installing" ||
           kind == "dlerror" || kind == "insterror" || kind == "bad";
}

// The line under "Update" for the state, in the panel's language
std::string cardLine(const std::string& st) {
    const int lang = s.settings.language;
    const std::string kind = cardField(st, 0);
    auto tr = [&](const char* es, const char* en, const char* fr) { return std::string(lang == 0 ? es : lang == 2 ? fr : en); };
    if (kind == "new") return tr("Versión ", "Version ", "Version ") + cardField(st, 1);
    if (kind == "download") {
        const std::string pct = cardField(st, 1);
        return tr("Descargando ", "Downloading ", "Téléchargement ") + (pct.empty() ? std::string("0") : pct) + "%";
    }
    if (kind == "ready" || kind == "installing") return tr("Instalando...", "Installing...", "Installation...");
    if (kind == "permission") return tr("Permite instalar y pulsa", "Allow installing, then press", "Autorisez, puis appuyez");
    return tr("Error: pulsa otra vez", "Error: press again", "Erreur : appuyez encore");
}

// The card's picture (premultiplied, rows top down) into its swapchain, again only when its line changes
void drawCard(const std::string& line) {
    if (s.cardSwapchain == XR_NULL_HANDLE) {
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                        XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        sc.format = s.srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
        sc.sampleCount = 1;
        sc.width = kCardTexW;
        sc.height = kCardTexH;
        sc.faceCount = 1;
        sc.arraySize = 1;
        sc.mipCount = 1;
        if (!ok(xrCreateSwapchain(s.session, &sc, &s.cardSwapchain), "xrCreateSwapchain (update card)")) {
            s.cardSwapchain = XR_NULL_HANDLE;
            return;
        }
        s.cardDrawn.clear();
    }
    if (line == s.cardDrawn) return;
    static bool fonts = false;
    if (!fonts) ui::initFonts(), fonts = true;
    ui::Canvas c;
    c.init(kCardTexW, kCardTexH);
    const float W = kCardTexW, H = kCardTexH;
    // a soft shadow, the paper, a darker rim, the fold's line, the wax seal at the top
    c.roundRect(10, 14, W - 4, H - 2, 18, ui::rgb(0, 0, 0, 0.30f));
    c.roundRect(4, 4, W - 10, H - 12, 16, ui::rgb(196, 170, 120));
    c.roundRect(10, 10, W - 16, H - 18, 12, ui::rgb(244, 232, 200));
    c.roundRect(30, 96, W - 36, 99, 1.5f, ui::rgb(200, 180, 140, 0.8f));
    c.circle(W * 0.5f - 3, 52, 34, ui::rgb(120, 22, 26));
    c.circle(W * 0.5f - 3, 52, 26, ui::rgb(168, 36, 40));
    c.circle(W * 0.5f - 3, 52, 9, ui::rgb(120, 22, 26));
    c.text(W * 0.5f - 3, 200, ui::kFontLarge, "Update", ui::rgb(70, 46, 24), 1);
    c.text(W * 0.5f - 3, 268, ui::kFontSmall, line.c_str(), ui::rgb(96, 70, 40), 1);
    uint32_t n = 0;
    xrEnumerateSwapchainImages(s.cardSwapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageOpenGLESKHR> images(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(s.cardSwapchain, n, &n, (XrSwapchainImageBaseHeader*)images.data());
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (n == 0 || XR_FAILED(xrAcquireSwapchainImage(s.cardSwapchain, &acq, &idx))) return;
    if (XR_SUCCEEDED(xrWaitSwapchainImage(s.cardSwapchain, &wait))) {
        std::vector<uint32_t> flipped(c.px.size());
        for (int y = 0; y < kCardTexH; y++)  // GL's row 0 is the bottom one
            memcpy(&flipped[size_t(y) * kCardTexW], &c.px[size_t(kCardTexH - 1 - y) * kCardTexW], kCardTexW * 4);
        glBindTexture(GL_TEXTURE_2D, images[idx].image);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kCardTexW, kCardTexH, GL_RGBA, GL_UNSIGNED_BYTE, flipped.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        s.cardDrawn = line;
    }
    XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(s.cardSwapchain, &rel);
}

// updatePad (as the eye switch): the right hand's ray on the card, and its trigger's press takes the next step
void updateUpdateCard(float* r) {
    s.cardAimed = false;
    XrVector3f o, d;
    float t = 0.0f;
    if (s.cardShown && aimRay(1, &o, &d) && rayQuad(o, d, s.cardPose, {kCardW, kCardW * kCardTexH / kCardTexW}, &t)) {
        s.cardAimed = true;
        s.cardHit = t;
    }
    const bool down = s.trig[1] > (s.cardTrigWas ? 0.4f : 0.6f);
    if (down && !s.cardTrigWas && s.cardAimed && !s.grabbed[1] && !s.gripDown[1]) {
        s.cardTrigHold = true;
        s.cardPressNs = monotonicNs();
        const std::string st = hostInfo("update");
        const std::string kind = cardField(st, 0);
        // a newer version or an error: download (again); downloaded or after the permission: install
        const char* step = kind == "ready" || kind == "permission" || kind == "insterror" ? "install"
                           : kind == "new" || kind == "dlerror" || kind == "bad"           ? "download"
                                                                                           : nullptr;
        if (step != nullptr) {
            hostUpdateStep(step);
            pointerHaptic(1, 0.5f);
            xrlog("update card: %s", step);
        }
    }
    s.cardTrigWas = down;
    if (s.cardTrigHold && s.trig[1] < 0.2f) s.cardTrigHold = false;
    if (s.cardTrigHold || s.cardAimed) *r = 0.0f;  // aimed at the card, the trigger is not the game's
}

// runFrame: the check once the session runs; the card at `at` (anchor 0: no frame shown this frame), its ray
int updateCardLayers(int anchor, const XrPosef& at, float frameScale, XrCompositionLayerQuad* out) {
    const Settings& st = s.settings;
    static bool checked = false;
    static bool installAsked = false;  // the download pressed on the card: installed when it is ready
    if (!checked && st.updateAtStart && s.focused) {
        checked = true;
        hostUpdateStep("check");
        xrlog("update card: GitHub looked at (update_check_start)");
    }
    const std::string state = hostInfo("update");
    const std::string kind = cardField(state, 0);
    if (kind == "download") installAsked = true;
    if (kind == "ready" && installAsked) {
        installAsked = false;
        hostUpdateStep("install");
        xrlog("update card: downloaded, the installer");
    }
    if (st.diorama || st.immersive || wqp::isOpen() || s_menuOpen.load() || !cardWanted(kind)) anchor = 0;
    s.cardShown = anchor != 0;
    if (!s.cardShown) {
        s.cardAimed = false;
        return 0;
    }
    drawCard(cardLine(state));
    if (s.cardSwapchain == XR_NULL_HANDLE || s.cardDrawn.empty()) return 0;
    // pinned at an angle, swaying a little; a small bump when pressed
    const float now = float(monotonicNs() % 1000000000000ull) * 1e-9f;
    const float press = clampf(1.0f - float(monotonicNs() - s.cardPressNs) * 1e-9f / 0.25f, 0.0f, 1.0f);
    const float roll = (-7.0f + 1.5f * std::sin(now * 2.2f)) * 0.0174532925f;
    const float size = kCardW * std::min(1.0f, frameScale) * (1.0f + 0.06f * press);
    XrCompositionLayerQuad& q = out[0];
    q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = s.space;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = s.cardSwapchain;
    q.subImage.imageRect = {{0, 0}, {kCardTexW, kCardTexH}};
    q.pose.orientation = qmulCard(at.orientation, {0.0f, 0.0f, std::sin(0.5f * roll), std::cos(0.5f * roll)});
    q.pose.position = at.position;
    q.size = {size, size * float(kCardTexH) / float(kCardTexW)};
    s.cardPose = q.pose;
    int layers = 1;
    XrVector3f o, d;
    if (s.cardAimed && aimRay(1, &o, &d)) {
        ensurePointerTextures();
        if (s.raySwapchain) rayLayer(o, d, s.cardHit, 0.003f, &out[layers++]);
    }
    return layers;
}

// The giant screen's 3D (the diorama sets its own eye shift every frame, pc_vr_diorama.cpp): the
// settings', clip.x += eye * strength * (w - focus), what is nearer than focus (w, game units) coming out
// of the screen. None during the title's flat screen (intro_2d), whatever stereo says.
// 1.1.3: in cutscenes and dialogues (wq_xr_set_scene_3d) everything stays behind the screen's plane: the
// focus no farther than the nearest character in the camera's view, the strength the settings' (they came
// out and were cut by the screen's edge). The Helmaroc King's demos (Outset, the Forsaken Fortress) keep
// coming out, but the nearest character no more than a third of the focus in front of the screen (focus at
// most 1.5 times its depth), so what comes out stays modest and less of it crosses the frame's edge. The
// focus eases (half-life 0.25 s).
float s_sceneFocus = 0.0f;  // the focus in effect (0: none yet)
int s_sceneLogged = 0;      // the last mode logged: 0 the game, 1 behind the screen, 2 the Helmaroc King
void updateScreenStereo() {
    const Settings& st = s.settings;
    if ((st.diorama || st.window || s_special.load()) && s.dioramaFrame && !s_cineScreen.load()) {
        s_stereoApplied[0] = -1.0f;  // the diorama's eye shift; the screen's applied again after it
        return;
    }
    const int hz = activeRefresh(s.settings);
    const float dt = hz > 0 ? 1.0f / float(hz) : 1.0f / 90.0f;
    const bool scene = s_scene.load(), king = scene && s_sceneKing.load();
    const float nearW = s_sceneNear.load();
    // 1.1.8: the eyes' separation in the world is the same whatever the screen's width (clip.x moves by a share of
    // the picture, which grows with the screen): strength x (the default width / the width), and with the
    // screen's world scale (screen_scale: more, the world smaller, so deeper). At the default width and scale
    // nothing changes. The Helmaroc's scenes (below) go through the same factor.
    const float widthK = (0.65f / clampf(st.width, 0.5f, 40.0f)) * st.screenScale;
    // 1.2.1: aiming the bow on the screen, its own depth (bow_stereo_strength), whatever the screen's width and
    // scale: the bow next to the camera, far nearer than the focus, moves across one eye's picture and the eyes
    // lose the focus at the normal depth. The normal value is left as it is, and back when the aim ends
    const float strength = s_bowScreen.load() ? st.bowStereoStrength : clampf(st.stereoStrength * widthK, 0.0f, 0.30f);
    const float userFocus = clampf(st.stereoFocus, 1.0f, 2500.0f);
    float target = userFocus;
    // (1.1.4: the floor of 20 units only for the scenes' focus; the settings' as they are)
    if (scene && nearW > 0.0f) target = std::max(std::min(userFocus, (king ? 1.5f : 1.0f) * nearW), 20.0f);
    if (s_sceneFocus <= 0.0f) s_sceneFocus = userFocus;
    s_sceneFocus = target + (s_sceneFocus - target) * std::exp2(-dt / 0.25f);
    const float focus = clampf(s_sceneFocus, 1.0f, 2500.0f);
    const int mode = king ? 2 : scene ? 1 : 0;
    if (mode != s_sceneLogged && screenStereo(st)) {
        s_sceneLogged = mode;
        xrlog("cinematic 3D: focus %.0f, strength %.3f (%s)", target, strength,
              mode == 2 ? "the Helmaroc King: coming out, at most a third of the focus"
              : mode == 1 ? "a cutscene or a dialogue: everything behind the screen" : "the game");
    }
    const bool stereo = screenStereo(st) && !s_introFlat.load();
    const float on = stereo ? 1.0f : 0.0f;
    if (on == s_stereoApplied[0] && std::fabs(strength - s_stereoApplied[1]) < 1e-5f &&
        std::fabs(focus - s_stereoApplied[2]) < 0.5f)
        return;
    s_stereoApplied[0] = on;
    s_stereoApplied[1] = strength;
    s_stereoApplied[2] = focus;
    aurora_xr_set_stereo(stereo, strength, focus);
}

void runFrame() {
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    s.frame = {XR_TYPE_FRAME_STATE};
    if (!ok(xrWaitFrame(s.session, &wi, &s.frame), "xrWaitFrame")) return;
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (!ok(xrBeginFrame(s.session, &bi), "xrBeginFrame")) return;
    readSettings(false);
    // the refresh changed (the mode, the panel, the options menu, a preset or the file): applied now
    if (s_refreshDirty || (s.refreshAsked != 0 && activeRefresh(s.settings) != s.refreshAsked)) {
        s_refreshDirty = false;
        setRefreshRate();
    }
    wqr::configure(s.session, s.settings.reprojection, s.settings.reprojectionRefine, s.settings.reprojectionEdges,
                   s.settings.reprojectionGrid, s.settings.reprojectionEdgeMode);  // (only acts when it changes)
    updatePerformance();
    pollGpuBusy();
    updateScreenStereo();
    locateHead();
    updatePad();
    updateTriggers();
    updateRumble();
    const bool screen = s.frame.shouldRender && copyNewestFrame();

    const XrCompositionLayerBaseHeader* layers[24];  // 1.6: three more, the eye switch's; 2.56: two, the card's
    uint32_t layerCount = 0;
    XrCompositionLayerQuad pointerQuads[2], panelQuad, labelQuad, frameQuads[4];
    s.hudShown = s.dialogueShown = false;
    // the options menu opens 1 m in front of the player, at eye height, facing them (the diorama)
    const bool menuOpen = s_menuOpen.load();
    if (menuOpen && !s.menuWasOpen) {
        WqXrHead head{};
        {
            std::lock_guard lock{s_shared};
            head = s_heads[(s_nextTag - 1) % kHeadHistory].head;
        }
        const XrQuaternionf q{head.rot[0], head.rot[1], head.rot[2], head.rot[3]};
        XrVector3f f = qrot(q, {0, 0, -1});
        f.y = 0.0f;
        f = vnorm(f);
        const float yaw = std::atan2(-f.x, -f.z);
        s.menuPose.orientation = {0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
        s.menuPose.position = {head.pos[0] + f.x, head.pos[1] - 0.1f, head.pos[2] + f.z};
        s.mouseX = s.mouseY = -1.0f;
        xrlog("options menu: the panel in front of the player, the laser pointer on");
    }
    s.menuWasOpen = menuOpen;
    XrCompositionLayerPassthroughFB room{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
    if (s.frame.shouldRender && updatePassthrough()) {  // the room first, the screen over it
        room.layerHandle = s.passthroughLayer;
        layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&room;
    }
    // the open roof (wq_sky.cpp): right over the room, under all the rest. It keeps drawing while it closes.
    XrCompositionLayerProjection skyLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView skyViews[2];
    if (s.frame.shouldRender) {
        // 1.6: over the room the walls keep 0.3 m at least, as before (roof_wall now goes down to 0)
        wqs::Room skyRoom{{0.0f, 0.0f}, -1.5f, s.settings.roofRadius,
                          s.passthroughRunning ? std::max(0.3f, s.settings.roofWall) : s.settings.roofWall};
        if (s.stageSpace != XR_NULL_HANDLE) {
            XrSpaceLocation sl{XR_TYPE_SPACE_LOCATION};
            if (XR_SUCCEEDED(xrLocateSpace(s.stageSpace, s.space, s.frame.predictedDisplayTime, &sl)) &&
                (sl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                skyRoom.centre[0] = sl.pose.position.x;
                skyRoom.centre[1] = sl.pose.position.z;
                skyRoom.floorY = sl.pose.position.y;
            }
        }
        const bool roof = s.settings.roofOpen && !s.settings.immersive;
        wqs::sceneTick(s.instance, s.session, s.space, s.frame.predictedDisplayTime, roof);
        // 1.6: without the room (passthrough off, or a headset without it) the open roof is the virtual beach:
        // the walls come down, the floor opens and an island rises out of the sea (wq_sky.cpp, which plays it
        // backwards when this goes off). Off with the roof closed: black around the screen, as before.
        // The setting, not the passthrough running: a special scene forcing the room on keeps the beach
        // rather than playing it all backwards and again (the review of 1.6)
        wq_sky_set_virtual(roof && (!s.settings.passthrough || !s.passthroughRunning && !s_special.load()));
        if (wqs::layer(s.session, s.space, s.frame.predictedDisplayTime, s.srgb, roof, skyRoom,
                       activeRefresh(s.settings), &skyLayer, skyViews))
            layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&skyLayer;
    }
    // The screen: one quad for both eyes, or in 3D one per eye over its half of the picture, at the
    // same place, so each eye sees its own picture of the scene.
    XrCompositionLayerQuad quads[2];
    // The diorama: each eye's half as drawn, for the eye where it was when the frame was drawn, with
    // the frustum it was drawn with; the compositor reprojects to where the eye is now.
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView projViews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                     {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    HeadSnap drawnFor;
    XrCompositionLayerQuad hud{XR_TYPE_COMPOSITION_LAYER_QUAD};
    // the room's ambience over the giant screen (Aurora patch 0034)
    XrCompositionLayerProjection ambProj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView ambViews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                    {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    // 1.6: the eye switch, over what is shown: 1 the giant screen, 2 the window (eyeSwitchLayers), at eyeAt
    int eyeAnchor = 0;
    XrPosef eyeAt{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrCompositionLayerQuad eyeQuads[3];
    // 2.56: the update card at the frame's top right corner (cardAnchor as eyeAnchor), its width's share
    int cardAnchor = 0;
    XrPosef cardAt{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    float cardScale = 1.0f;
    XrCompositionLayerQuad cardQuads[2];
    if (screen && s.dioramaFrame && s.sideBySide && headForTag(s.frameTag, drawnFor)) {
        // left | right | HUD (Aurora patch 0026), or left | right
        // (then the window's ambience's left | right, Aurora patch 0034)
        const int32_t eyeW = int32_t(s.screenW / ((s.hudFrame ? 3 : 2) + (s.ambientFrame ? 2 : 0)));
        // the frustum the frame was drawn with: the head's, or the one the game fitted to the window
        const XrFovf fov = drawnFor.fitted
                               ? XrFovf{std::atan(drawnFor.fit[0]), std::atan(drawnFor.fit[1]), std::atan(drawnFor.fit[3]),
                                        std::atan(drawnFor.fit[2])}
                               : XrFovf{std::atan(drawnFor.head.tanLeft), std::atan(drawnFor.head.tanRight),
                                        std::atan(drawnFor.head.tanUp), std::atan(drawnFor.head.tanDown)};
        // reprojection (xr.ini reprojection, wq_reproj.cpp): the eyes drawn again for where they are now, from this
        // frame's eyes and depth, into its own swapchain; when it cannot (off, or no depth with this frame), as before
        // (whether the frame is a window's is its own, kept with it: here only where the window stands now, for the
        // mask done again for the eye now)
        const XrPosef reprojWindowAt = windowPose(s.settings);
        if (!(s.settings.reprojection > 0 &&
              wqr::render(s.session, s.space, s.frame.predictedDisplayTime, s.frameTag, s.srgb, &reprojWindowAt,
                          0.5f * s.settings.windowWidth, 0.5f * s.settings.windowWidth * 9.0f / 16.0f, projViews)) &&
            // 2.5: the screen swapchain without this frame's eyes: the last pass reprojected, as it was
            !(!s.eyesInScreen && wqr::lastPass(projViews))) {
            for (int eye = 0; eye < 2; eye++) {
                projViews[eye].pose = drawnFor.eyes[eye];
                projViews[eye].fov = fov;
                projViews[eye].subImage.swapchain = s.swapchain;
                // a flat frame (a menu open) has the left eye's picture only, for both
                const int src = s.stereoFrame ? eye : 0;
                projViews[eye].subImage.imageRect = {{src * eyeW, 0}, {eyeW, int32_t(s.screenH)}};
            }
        }
        proj.space = s.space;
        proj.viewCount = 2;
        proj.views = projViews;
        // the eyes carry the table's mask in their alpha: the room shows around the model
        if (s.hudFrame) proj.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        // the window's wooden frame (screen_frame, as the giant screen's): four opaque quads at the
        // window's plane around its rectangle, under the eyes' pictures, so what comes out of the window
        // (the pop-out) and what flies in the room are drawn over it; outside the window the pictures'
        // alpha is 0 (Aurora patch 0030), so the frame shows there
        if (s.hudFrame && s.settings.screenFrame && !s.settings.immersive && (drawnFor.windowFrame || s.settings.window)) {
            const Settings& st = s.settings;
            const int fl = frameLayers(windowPose(st), {st.windowWidth, st.windowWidth * 9.0f / 16.0f}, frameQuads);
            for (int i = 0; i < fl; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&frameQuads[i];
        }
        layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&proj;
        // 1.6: the eye switch above the window (its frame included)
        if (s.settings.window && !s.settings.immersive) {
            const Settings& st = s.settings;
            const float top = 0.5f * st.windowWidth * 9.0f / 16.0f + (st.screenFrame ? 0.02f * st.windowWidth : 0.0f);
            eyeAnchor = 2;
            eyeAt.orientation = windowPose(st).orientation;
            eyeAt.position = onWindow(st, 0.0f, top + kEyeAbove, 0.0f);
            cardAnchor = 2;
            cardAt.orientation = eyeAt.orientation;
            cardScale = st.windowWidth / 1.2f;
            cardAt.position = onWindow(st, 0.5f * st.windowWidth - 0.10f * std::min(1.0f, cardScale), top - 0.02f, 0.012f);
        }
        // the room's ambience through the window (Aurora patch 0034): its eyes after the HUD, drawn for
        // the frame's head pose with the head's own frustum (not the one fitted to the window)
        if (s.ambientFrame && s.hudFrame) {
            const XrFovf afov{std::atan(drawnFor.head.tanLeft), std::atan(drawnFor.head.tanRight),
                              std::atan(drawnFor.head.tanUp), std::atan(drawnFor.head.tanDown)};
            for (int eye = 0; eye < 2; eye++) {
                ambViews[eye].pose = drawnFor.eyes[eye];
                ambViews[eye].fov = afov;
                ambViews[eye].subImage.swapchain = s.swapchain;
                ambViews[eye].subImage.imageRect = {{(3 + eye) * eyeW, 0}, {eyeW, int32_t(s.screenH)}};
            }
            ambProj.space = s.space;
            ambProj.viewCount = 2;
            ambProj.views = ambViews;
            ambProj.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&ambProj;
        }
        if (s.hudFrame) {
            const Settings& st = s.settings;
            const float r = st.sphere ? 0.5f * st.tableWidth : 0.5f * st.tableDepth;
            // the model's middle (the bubble's is 0.35 radii above Link, pc_vr_diorama.cpp)
            const float midY = st.sphere ? -st.tableHeight + 0.35f * r : -st.tableHeight + 0.1f;
            hud.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            hud.space = s.space;
            hud.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            hud.subImage.swapchain = s.swapchain;
            hud.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
            const XrRect2Di full{{2 * eyeW, 0}, {eyeW, int32_t(s.screenH)}};
            const bool panelOpen = wqp::isOpen();
            if (s_menuOpen.load()) {
                // the options menu: the panel floating in front of the player, where it opened
                const float w = 1.3f, h = hudHeight(w, eyeW);
                hud.subImage.imageRect = full;
                hud.pose = s.menuPose;
                hud.size = {w, h};
                layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&hud;
                const int pl = updatePointer(hud.pose, hud.size, pointerQuads);
                for (int i = 0; i < pl; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&pointerQuads[i];
            } else if (drawnFor.windowFrame || st.window) {
                // (the frame says so: the window mode's, or a special scene's in any mode)
                // the window: a dialogue's message box (the bottom of the 2D, as the diorama's) on a
                // panel just above it, or the HUD on a panel just below it, as wide as the window and
                // turned with it. The HUD is taken by a grip with its trigger held (1.1.4: window_hud_pose,
                // window_hud_scale); a grip alone takes the window, the dialogues' panel is not taken.
                const float hh = 0.5f * st.windowWidth * 9.0f / 16.0f;
                hud.pose.orientation = windowPose(st).orientation;
                // the HUD where the window puts it (x, y, z in its space, w x h), then moved, turned and
                // sized by a grip on it (window_hud_pose, window_hud_scale; 1.1.4), and taken by a grip
                auto placeWindowHud = [&](float x, float y, float z, float w, float h) {
                    const float* o = st.windowHudPose;
                    const XrQuaternionf q = windowPose(st).orientation;
                    const float yaw = o[3] * 0.0174532925f;
                    const XrQuaternionf t{0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
                    hud.pose.position = onWindow(st, x + o[0], y + o[1], z + o[2]);
                    hud.pose.orientation = {q.w * t.x + q.x * t.w + q.y * t.z - q.z * t.y,
                                            q.w * t.y - q.x * t.z + q.y * t.w + q.z * t.x,
                                            q.w * t.z + q.x * t.y - q.y * t.x + q.z * t.w,
                                            q.w * t.w - q.x * t.x - q.y * t.y - q.z * t.z};
                    hud.size = {w * st.windowHudScale, h * st.windowHudScale};
                    s.hudShown = !panelOpen;
                    s.hudPanel = hud.pose;
                    s.hudSize = hud.size;
                };
                if (st.windowHudOn) {
                    // window_hud_on: the HUD, dialogues and all, over the window itself, as on a TV: its
                    // rectangle a centimetre in front, moving and scaling with it. With the pop-out on,
                    // a centimetre in front of what comes out instead (up to 0.6 m), the same size to
                    // the eye: the compositor draws the quad over the eyes' pictures whatever their
                    // depth, so a HUD behind something that came out would be seen through it (as if
                    // it were transparent)
                    const bool special = drawnFor.windowFrame && (s_special.load() || !st.window);
                    const float popout =
                        special ? std::min(st.windowPopoutSpecial, st.windowDepthSpecial - 0.02f)
                                : st.windowPopoutOn && !st.immersive ? std::min(st.windowPopout, st.windowDepth - 0.02f) : 0.0f;
                    const float z = 0.01f + clampf(popout, 0.0f, 0.6f);
                    const float shrink = clampf((st.windowDistance - z) / std::max(st.windowDistance, 0.1f), 0.3f, 1.0f);
                    hud.subImage.imageRect = full;
                    placeWindowHud(0.0f, 0.0f, z, st.windowWidth * shrink, 2.0f * hh * shrink);
                } else if (s_dialogue.load()) {
                    const int32_t x0 = int32_t(eyeW * 0.08f), y0 = int32_t(s.screenH * 0.60f);
                    const int32_t cw = int32_t(eyeW * 0.84f), ch = int32_t(s.screenH * 0.38f);
                    hud.subImage.imageRect = {{2 * eyeW + x0, y0}, {cw, ch}};
                    const float w = 0.8f * st.windowWidth, h = hudHeight(w, eyeW) * (0.38f / 0.84f);  // (cw x ch's share)
                    hud.pose.position = onWindow(st, 0.0f, hh + 0.03f + 0.5f * h, 0.0f);
                    hud.size = {w, h};
                } else {
                    const float w = st.windowWidth, h = hudHeight(w, eyeW);
                    hud.subImage.imageRect = full;
                    placeWindowHud(0.0f, -hh - 0.02f - 0.5f * h, 0.0f, w, h);
                }
                if (!panelOpen) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&hud;
            } else if (s_talk.load() && st.talkScreen) {
                // the talk zoom (a cutscene or a dialogue, talk_screen): the game's whole 2D (the
                // dialogue box, the cutscene's bars and captions) on a large panel left of the bubble,
                // its middle at the bubble's, facing the player. (The eyes' pictures are the head's
                // views of the model: there is no picture of the game camera's own to show; drawing
                // the world a third time for one would cost as much as an eye.)
                const float w = std::max(1.2f, st.hudWidth), h = hudHeight(w, eyeW);
                hud.subImage.imageRect = full;
                hud.pose.position = {st.tableX - r - 0.08f - 0.5f * w, std::min(midY, latestHeadPos().y - 0.1f),
                                     -st.tableDistance};
                hud.pose.orientation = facingPlayer(hud.pose.position);
                hud.size = {w, h};
                if (!panelOpen) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&hud;
            } else if (s_dialogue.load()) {
                // a dialogue: the message box (the bottom of the 2D) on its own panel above the model,
                // `dialogue_back` behind its middle (larger with the distance, the text the same size to
                // the eye), where a grip moved it (dialogue_offset), facing the player
                const int32_t x0 = int32_t(eyeW * 0.08f), y0 = int32_t(s.screenH * 0.60f);
                const int32_t cw = int32_t(eyeW * 0.84f), ch = int32_t(s.screenH * 0.38f);
                hud.subImage.imageRect = {{2 * eyeW + x0, y0}, {cw, ch}};
                const float w = 1.1f * (st.tableDistance + st.dialogueBack) / std::max(0.3f, st.tableDistance);
                const float h = hudHeight(w, eyeW) * (0.38f / 0.84f);  // (cw x ch's share, 2.5)
                // above the model, but never higher than the eyes (a large bubble's top can be far above)
                const float aboveY = std::min(midY + r + 0.08f + 0.5f * h, latestHeadPos().y - 0.05f);
                hud.pose.position = {st.tableX + st.dialogueOffset[0], aboveY + st.dialogueOffset[1],
                                     -(st.tableDistance + st.dialogueBack) + st.dialogueOffset[2]};
                hud.pose.orientation = facingPlayer(hud.pose.position);
                hud.size = {w, h};
                if (!panelOpen) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&hud;
                s.dialogueShown = !panelOpen;
                s.dialoguePanel = hud.pose;
                s.dialogueSize = hud.size;
            } else {
                // the HUD: a large panel fixed in the room (hud_pose), where a grip on it put it
                const float w = st.hudWidth, h = hudHeight(w, eyeW);
                hud.subImage.imageRect = full;
                hud.pose.position = {st.hudPose[0], st.hudPose[1], st.hudPose[2]};
                const float yaw = st.hudPose[3] * 0.0174532925f;
                hud.pose.orientation = {0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
                hud.size = {w, h};
                layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&hud;
                s.hudShown = !panelOpen;
                s.hudPanel = hud.pose;
                s.hudSize = hud.size;
            }
        }
    } else if (screen) {
        const Settings& st = s.settings;
        const int screenEyes = s.sideBySide ? 2 : 1;
        const int32_t eyeW = int32_t(s.screenW / (screenEyes + (s.ambientFrame ? 2 : 0)));
        const int eyes = s.stereoFrame ? 2 : 1;
        // where the grips put it (screen_x, height, distance, screen_yaw), as wide as `width`, as tall
        // as the picture (Aurora's buffer has its aspect, patch 0032: no bars in widescreen)
        const XrPosef screenAt = screenPose(st);
        const XrExtent2Df screenSize{st.width, st.width * float(s.screenH) / float(eyeW)};
        // the wooden frame first (behind nothing: around the picture), then the picture
        if (st.screenFrame) {
            const int fl = frameLayers(screenAt, screenSize, frameQuads);
            for (int i = 0; i < fl; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&frameQuads[i];
        }
        for (int eye = 0; eye < eyes; eye++) {
            XrCompositionLayerQuad& quad = quads[eye];
            quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            quad.space = s.space;
            quad.eyeVisibility = eyes == 1 ? XR_EYE_VISIBILITY_BOTH
                                 : eye == 0 ? XR_EYE_VISIBILITY_LEFT
                                            : XR_EYE_VISIBILITY_RIGHT;
            quad.subImage.swapchain = s.swapchain;
            quad.subImage.imageRect = {{eye * eyeW, 0}, {eyeW, int32_t(s.screenH)}};
            quad.pose = screenAt;
            quad.size = screenSize;
            layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&quad;
        }
        // 1.6: the eye switch above the giant screen (its frame included: frameLayers' bar)
        eyeAnchor = 1;
        eyeAt.orientation = screenAt.orientation;
        eyeAt.position = onScreen(st, 0.0f, 0.5f * screenSize.height + (st.screenFrame ? 0.02f * st.width : 0.0f) +
                                                kEyeAbove, 0.0f);
        cardAnchor = 1;
        cardAt.orientation = screenAt.orientation;
        cardScale = screenSize.width / 1.2f;
        cardAt.position = onScreen(st, 0.5f * screenSize.width - 0.10f * std::min(1.0f, cardScale),
                                   0.5f * screenSize.height + (st.screenFrame ? 0.02f * st.width : 0.0f) - 0.02f, 0.012f);
        // the room's ambience (Aurora patch 0034): its eyes drawn for the head pose of the frame's tag
        // with the head's frustum, over the screen (their alpha 0 where it is)
        HeadSnap ambFor;
        if (s.ambientFrame && headForTag(s.frameTag, ambFor)) {
            const XrFovf fov{std::atan(ambFor.head.tanLeft), std::atan(ambFor.head.tanRight),
                             std::atan(ambFor.head.tanUp), std::atan(ambFor.head.tanDown)};
            for (int eye = 0; eye < 2; eye++) {
                ambViews[eye].pose = ambFor.eyes[eye];
                ambViews[eye].fov = fov;
                ambViews[eye].subImage.swapchain = s.swapchain;
                ambViews[eye].subImage.imageRect = {{(screenEyes + eye) * eyeW, 0}, {eyeW, int32_t(s.screenH)}};
            }
            ambProj.space = s.space;
            ambProj.viewCount = 2;
            ambProj.views = ambViews;
            ambProj.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&ambProj;
        }
        // the options menu on the screen: the laser pointer at it
        if (menuOpen && !wqp::isOpen()) {
            const int pl = updatePointer(quads[0].pose, quads[0].size, pointerQuads);
            for (int i = 0; i < pl; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&pointerQuads[i];
        }
    }
    // 1.6: the eye switch (none in the diorama, the immersive mode, without the room or with a panel open)
    if (s.frame.shouldRender) {
        const int el = eyeSwitchLayers(screen ? eyeAnchor : 0, eyeAt, eyeQuads);
        for (int i = 0; i < el; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&eyeQuads[i];
        // 2.56: the update card on the frame
        const int cl = updateCardLayers(screen ? cardAnchor : 0, cardAt, cardScale, cardQuads);
        for (int i = 0; i < cl; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&cardQuads[i];
    }
    // the settings panel over everything, in either mode, with the laser pointer; or, in the diorama,
    // a faint ray where a hand points at the HUD or the dialogues (a grip there takes them)
    if (wqp::isOpen()) {
        const int pl = updatePanelPointer(pointerQuads);
        if (wqp::layer(s.space, &panelQuad)) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&panelQuad;
        for (int i = 0; i < pl; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&pointerQuads[i];
    } else if (!menuOpen && !s_laserOn.load() && (s.settings.diorama || s.settings.window) && (s.hudShown || s.dialogueShown)) {
        const int pl = updatePanelRays(pointerQuads);
        for (int i = 0; i < pl; i++) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&pointerQuads[i];
    }
    // the immersive mode's laser, from the right hand while aiming (1.3.4): its ray for the game, every frame
    // (2.5: the model's and the window's too)
    XrCompositionLayerQuad laserQuad, laserDot;
    float turnX = 0.0f, turnY = 0.0f;
    if (s.settings.immersive || s.settings.diorama || s.settings.window) {
        XrVector3f lo, ld;
        const bool have = aimRay(1, &lo, &ld);
        // 2.5: the window's edges (the outer fifth of each half, and beyond it) turn the camera while aiming
        // 2.61: off: the window aims as the immersive mode now (no first-person camera to turn)
        if (false && have && s_laserOn.load() && s.settings.window && !s.settings.immersive && !menuOpen) {
            const Settings& st = s.settings;
            const XrPosef wp = windowPose(st);
            const XrQuaternionf inv{-wp.orientation.x, -wp.orientation.y, -wp.orientation.z, wp.orientation.w};
            const XrVector3f o = qrot(inv, vsub(lo, wp.position)), d = qrot(inv, ld);
            if (d.z < -1e-3f && o.z > 0.0f) {
                const float t = -o.z / d.z;
                const float u = (o.x + d.x * t) / (0.5f * st.windowWidth);
                const float v = (o.y + d.y * t) / (0.5f * st.windowWidth * 9.0f / 16.0f);
                auto edge = [](float a) {
                    const float m = std::fabs(a);
                    // (half the stick at most: the camera at half the speed of the first try)
                    const float k = m <= 0.8f ? 0.0f : m >= 1.0f ? 0.5f : (m - 0.8f) / 0.2f * 0.4f;
                    return a < 0.0f ? -k : k;
                };
                (void)u;  // (sideways: the player's own stick, 2.5)
                turnY = edge(v);
            }
        }
        {
            std::lock_guard lock{s_laserLock};
            s_laserValid = have;
            if (have) {
                s_laserRay[0] = lo.x, s_laserRay[1] = lo.y, s_laserRay[2] = lo.z;
                s_laserRay[3] = ld.x, s_laserRay[4] = ld.y, s_laserRay[5] = ld.z;
            }
        }
        if (have && s_laserOn.load() && !menuOpen) {
            ensurePointerTextures();
            const float laserLen = std::max(s_laserLength.load(), 0.3f);
            if (s.raySwapchain) {
                rayLayer(lo, ld, laserLen, 0.003f, &laserQuad);
                layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&laserQuad;
            }
            if (!s.laserDotSwapchain) s.laserDotSwapchain = makePointerTexture(64, 64, 2);
            if (s.laserDotSwapchain) {
                const XrVector3f at = vadd(lo, vscale(ld, laserLen));
                laserDot = {XR_TYPE_COMPOSITION_LAYER_QUAD};
                laserDot.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                laserDot.space = s.space;
                laserDot.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                laserDot.subImage.swapchain = s.laserDotSwapchain;
                laserDot.subImage.imageRect = {{0, 0}, {64, 64}};
                laserDot.pose.orientation = facingPlayer(at);
                laserDot.pose.position = at;
                // about the same size to the eye, near or far
                const float size = std::max(0.03f, laserLen * 0.025f);
                laserDot.size = {size, size};
                layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&laserDot;
            }
        }
    }
    s_aimTurnX.store(turnX);
    s_aimTurnY.store(turnY);
    // the model's (or the window's, or the screen's) size while both hands scale it, above it; or the
    // world's scale while the right stick changes it (a grip held)
    if (SDL_GetTicks() < s.sizeShownUntil) {
        Settings st = s.settings;
        if (s_introFlat.load() || s_cineScreen.load()) st.diorama = st.window = false;  // the title, a cutscene: the screen
        const bool flat = !st.diorama && !st.window;
        const float r = st.sphere ? 0.5f * st.tableWidth : 0.5f * st.tableDepth;
        const float midY = st.sphere ? -st.tableHeight + 0.35f * r : -st.tableHeight + 0.1f;
        const float screenH = s.screenW > 0 ? st.width * float(s.screenH) / float(s.sideBySide ? s.screenW / 2 : s.screenW)
                                            : st.width * 9.0f / 16.0f;
        XrPosef at;
        at.position = st.window ? onWindow(st, 0.0f, 0.5f * st.windowWidth * 9.0f / 16.0f + 0.05f, 0.0f)
                      : flat    ? onScreen(st, 0.0f, 0.5f * screenH + 0.06f * st.width + 0.1f, 0.0f)
                                : XrVector3f{st.tableX, midY + r + 0.05f, -st.tableDistance};
        at.orientation = facingPlayer(at.position);
        char text[64];
        const int lines = s_windowLines.load();
        const int lang = st.language;  // the settings panel's language: es, en, fr
        static const char* const kWorld[] = {"Mundo", "World", "Monde"};
        static const char* const kScale[] = {"Escala", "Scale", "\xc3\x89" "chelle"};
        static const char* const kAmbience[] = {"Ambiente", "Ambience", "Ambiance"};
        static const char* const kMax[] = {"m\xc3\xa1x", "max", "max"};
        static const char* const kCamera[] = {"C\xc3\xa1mara", "Camera", "Cam\xc3\xa9ra"};
        static const char* const kDepth[] = {"Fondo", "Depth", "Profondeur"};
        if (s.labelWhat == 1)
            snprintf(text, sizeof text, "%s %.0f m", kWorld[lang], st.tableSpan);
        else if (s.labelWhat == 2)
            snprintf(text, sizeof text, "%s %.2f", kScale[lang], st.windowScale);
        else if (s.labelWhat == 3)
            snprintf(text, sizeof text, "%s x%.2f", kAmbience[lang], st.ambientScale);
        else if (s.labelWhat == 4 && s.stickBow)
            snprintf(text, sizeof text, "3D %.3f", st.bowStereoStrength);
        else if (s.labelWhat == 4)
            snprintf(text, sizeof text, "%s %.2f", kScale[lang], st.screenScale);
        else if (s.labelWhat == 5)
            snprintf(text, sizeof text, "%s %+.2f m", kCamera[lang], st.immersive ? st.immersiveLift : st.windowLift);
        else if (s.labelWhat == 6)
            snprintf(text, sizeof text, "%s %+.2f m", kCamera[lang], st.screenCamDepth);
        else if (s.labelWhat == 7)
            snprintf(text, sizeof text, "%s %.2f m", kDepth[lang], st.immersive ? st.immersiveDepth : st.windowDepth);
        else if (s.labelWhat == 8)
            snprintf(text, sizeof text, "Link %.2f m", st.immersiveLink);
        else if (s.labelWhat == 9)
            // 1.5: at the start, how the settings panel opens (L3 did up to 1.1.9)
            snprintf(text, sizeof text, "%s", lang == 0 ? "Grip izquierdo + Y: men\xc3\xba VR"
                                              : lang == 2 ? "Grip gauche + Y : menu VR" : "Left grip + Y: VR menu");
        else if (st.window && lines > 0)
            // the window: its resolution (windowLines) and its limit
            snprintf(text, sizeof text, "%.2f m \xc2\xb7 %.2f \xc2\xb7 %s %.1f m", st.windowWidth,
                     lines / 1080.0f, kMax[lang], kWindowMaxWidth);
        else
            snprintf(text, sizeof text, "%.2f m", st.window ? st.windowWidth : flat ? st.width : st.tableWidth);
        if (lang != 1) {  // a decimal comma in Spanish and French
            for (char* c = text; *c; c++)
                if (*c == '.') *c = ',';
        }
        if (wqp::label(text, at, s.space, &labelQuad)) {
            // the screen's far away: the label as large to the eye as the window's at 2 m
            if (flat) {
                const float k = std::max(1.0f, st.distance / 2.0f);
                labelQuad.size.width *= k;
                labelQuad.size.height *= k;
            }
            layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&labelQuad;
        }
    }
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = s.frame.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layers;
    ok(xrEndFrame(s.session, &ei), "xrEndFrame");
}

void threadMain() {
    JNIEnv* env = nullptr;
    if (s.vm) s.vm->AttachCurrentThread(&env, nullptr);
    if (!initEgl() || !initSession() || !initActions() || !initCopy()) {
        xrlog("headset layer failed; the game stays in its window");
        aurora_xr_present_enable(false);
        return;
    }
    wqr::init({s.display, s.createImage, s.destroyImage, s.nativeClientBuffer, s.imageTargetTexture});
    wqp::init({hostGet, hostSet, hostResetPosition, hostResetPanels, hostInfo, hostUpdateStep}, s.session, s.srgb);
    s.panelReady = true;
    xrlog("headset layer ready; waiting for the session");
    while (!s.exiting) {
        pollEvents();
        if (!s.running) {
            updatePad();  // attach the gamepad early, released while not focused
            usleep(10000);
            continue;
        }
        runFrame();
    }
    xrlog("session over");
    if (s.vm) s.vm->DetachCurrentThread();
}

}  // namespace

extern "C" void wq_xr_set(const char* key, const char* value) {
    static std::mutex fileMutex;
    std::lock_guard lock{fileMutex};
    if (s.settingsPath[0] == '\0' || key == nullptr || value == nullptr) return;
    // the options menu's Frecuencia: the key of the current mode (1.1.9)
    if (!strcmp(key, "mode_refresh")) {
        std::lock_guard shared{s_shared};
        key = activeRefreshKey(s_sharedSettings);
    }
    std::vector<std::string> lines;
    if (FILE* f = fopen(s.settingsPath, "r")) {
        char line[512];
        while (fgets(line, sizeof line, f)) lines.emplace_back(line);
        fclose(f);
    }
    // the lines of `k` (the last one counts, as readSettings reads them)
    auto isKey = [](const std::string& l, const char* k) {
        const size_t keyLen = strlen(k);
        const char* p = l.c_str();
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, k, keyLen) != 0) return false;
        const char* q = p + keyLen;
        while (*q == ' ' || *q == '\t') q++;
        return *q == '=';
    };
    auto set = [&](const char* k, const char* v) {
        bool replaced = false;
        for (std::string& l : lines) {
            if (!isKey(l, k)) continue;
            l = std::string(k) + " = " + v + "\n";
            replaced = true;
        }
        if (!replaced) lines.push_back(std::string(k) + " = " + v + "\n");
    };
    auto get = [&](const char* k) {
        std::string v;
        for (const std::string& l : lines) {
            if (!isKey(l, k)) continue;
            v = l.substr(l.find('=') + 1);
            while (!v.empty() && (v[0] == ' ' || v[0] == '\t')) v.erase(0, 1);
            while (!v.empty() && strchr(" \t\r\n", v.back()) != nullptr) v.pop_back();
        }
        return v;
    };
    if (!strcmp(key, "perf_preset")) {
        // a preset chosen: its values written now; the resolutions applied by the game once the layer
        // has read them (pc_menu.cpp syncVrResolution, next frame)
        const int preset = presetIndex(value);
        set("perf_preset", kPresetNames[preset]);
        if (preset > 0) {
            for (const PresetKey& k : kPresetKeys) set(k.key, k.value[preset - 1]);
        }
    } else if (!strcmp(key, "mode") && (!strcmp(value, "pantalla") || !strcmp(value, "pantalla3d"))) {
        // Pantalla and Pantalla 3D (1.1.9): one key each, as older files have them
        set("mode", "pantalla");
        set("stereo", !strcmp(value, "pantalla3d") ? "1" : "0");
    } else {
        // the flat screen's refresh changed in a file without the other modes' keys (older ones, which
        // follow it): they keep the rate they had, each mode's its own from now on
        if (!strcmp(key, "refresh")) {
            const std::string before = get("refresh");
            for (const char* k : {"stereo_refresh", "window_refresh", "diorama_refresh"})
                if (!before.empty() && get(k).empty()) set(k, before.c_str());
        }
        set(key, value);
        // one of a preset's values changed by hand: the preset is personal from now on
        const char* want = presetValue(presetIndex(get("perf_preset").c_str()), key);
        if (want != nullptr && std::fabs(atof(want) - atof(value)) > 1e-4) {
            set("perf_preset", "personal");
            xrlog("settings: perf_preset = personal (%s changed by hand)", key);
        }
    }
    if (FILE* f = fopen(s.settingsPath, "w")) {
        for (const std::string& l : lines) fputs(l.c_str(), f);
        fclose(f);
    }
    {
        // the preset at once for wq_xr_perf_preset (the rest when the layer reads the file, next frame)
        std::lock_guard shared{s_shared};
        s_sharedSettings.perfPreset = presetIndex(get("perf_preset").c_str());
    }
    s_settingsDirty = true;
    xrlog("settings: %s = %s (options menu)", key, value);
}

// The Rendimiento preset in effect (pc_vr_diorama.cpp mirrors it into the options menu's row), or
// "" without the headset layer.
extern "C" const char* wq_xr_perf_preset(void) {
    if (s.settingsPath[0] == '\0') return "";
    std::lock_guard lock{s_shared};
    return kPresetNames[s_sharedSettings.perfPreset];
}

extern "C" bool wq_xr_value(const char* key, char* out, int size) {
    if (s.settingsPath[0] == '\0' || key == nullptr || out == nullptr || size <= 0) return false;
    std::string v;
    {
        std::lock_guard lock{s_shared};
        v = settingValue(s_sharedSettings, key);
    }
    if (v.empty()) return false;
    snprintf(out, size, "%s", v.c_str());
    return true;
}

extern "C" int wq_xr_resolution(int* base) {
    if (s.settingsPath[0] == '\0') return -1;
    std::lock_guard lock{s_shared};
    const Settings& st = s_sharedSettings;
    const int lines = activeResolution(st);
    if (base != nullptr) *base = lines;
    if (!st.window || s_introFlat.load() || s_cineScreen.load()) {  // (the title, a cutscene: the screen's lines, whole)
        s_windowLines.store(0);
        return lines;
    }
    // the window: all of window_resolution, or fewer as it grows (window_res_by_size), from the lines it
    // has now; the dynamic resolution's steps come after (pc_vr_dynres.cpp), from these as the top
    static int last = 0;
    const int now = windowLinesOf(st, lines, s_windowLines.load());
    if (now != last) {
        xrlog("window: %.2f m wide (limit %.1f m): %d lines of window_resolution %d%s", st.windowWidth,
              kWindowMaxWidth, now, lines, st.windowResBySize ? " (by its size)" : "");
        last = now;
    }
    s_windowLines.store(now);
    return now;
}

extern "C" const char* wq_xr_resolution_key(void) {
    std::lock_guard lock{s_shared};
    return activeResolutionKey(s_sharedSettings);
}

// 2.5 (eye_aspect): the shape (width / height) the game's buffer should have, 0 for the window's. The immersive
// mode and the model draw each eye with the head's frustum (pc_vr_diorama.cpp), nearly square, into a buffer of
// the window's shape (1.87:1): ~1.6 times the pixels across that the eye gets. Their own resolution key decides
// (as activeResolution): the title or a cutscene on the giant screen keep the window's shape. In steps of 0.05,
// so a frustum that moves a little (the IPD) does not make the buffers anew. The game thread, every frame.
extern "C" float wq_xr_eye_aspect(float windowAspect) {
    if (windowAspect > 0.0f) s_windowAspect.store(windowAspect, std::memory_order_relaxed);
    if (s.settingsPath[0] == '\0') return 0.0f;
    std::lock_guard lock{s_shared};
    const Settings& st = s_sharedSettings;
    if (!st.eyeAspect) return 0.0f;
    const char* key = activeResolutionKey(st);
    if (strcmp(key, "immersive_resolution") != 0 && strcmp(key, "diorama_resolution") != 0) return 0.0f;
    const float a = s_headAspect.load(std::memory_order_relaxed);
    if (!(a > 0.5f && a < 3.0f)) return 0.0f;
    const float stepped = std::round(a * 20.0f) / 20.0f;
    // never wider than the window's (nothing to gain)
    return windowAspect > 0.0f && stepped >= windowAspect ? 0.0f : stepped;
}

extern "C" void wq_xr_set_camera_heading(float heading, bool rotate, bool dialogue) {
    s_camHeading.store(heading);
    s_camHeadingValid.store(true);
    s_rotateStick.store(rotate);
    s_dialogue.store(dialogue);
}

extern "C" void wq_xr_set_cinematic(bool cinematic) { s_cinematic.store(cinematic); }

extern "C" void wq_xr_set_scene_3d(bool scene, bool king, float nearest) {
    s_scene.store(scene);
    s_sceneKing.store(king);
    s_sceneNear.store(nearest);
}

extern "C" void wq_xr_set_special(bool special) {
    s_special.store(special);  // logged by the game ("[vr] special scene")
}

extern "C" void wq_xr_set_talk(bool talk) {
    s_talk.store(talk);  // logged by the game ("[vr] talk zoom")
}

extern "C" void wq_xr_reset_position(void) {
    if (s.settingsPath[0] == '\0') return;
    resetPositions(wq_xr_set);
}

extern "C" bool wq_xr_laser_ray(float* origin, float* direction) {
    std::lock_guard lock{s_laserLock};
    if (!s_laserValid) return false;
    for (int i = 0; i < 3; i++) origin[i] = s_laserRay[i], direction[i] = s_laserRay[3 + i];
    return true;
}

extern "C" void wq_xr_set_laser(bool on, float length) {
    s_laserOn.store(on);
    s_laserLength.store(length);
}

extern "C" void wq_xr_set_bow_screen(bool on) {
    if (s_bowScreen.exchange(on) != on) xrlog("the bow on the screen: %s", on ? "its own 3D depth" : "over");
}

// 1.6: the eye switch's frames from the game (a size that differs from the frames before drops them: all four
// come at the same size)
extern "C" void wq_xr_set_eye_texture(int frame, const uint8_t* rgba, int w, int h) {
    if (frame < 0 || frame > 3 || rgba == nullptr || w <= 0 || h <= 0 || w > 1024 || h > 1024) return;
    std::lock_guard lock{s_eyeLock};
    if (w != s_eyeW || h != s_eyeH) {
        for (std::vector<uint8_t>& p : s_eyePixels) p.clear();
        s_eyeW = w;
        s_eyeH = h;
    }
    s_eyePixels[frame].assign(rgba, rgba + size_t(w) * size_t(h) * 4);
    s_eyeDirty = true;
}

extern "C" int wq_xr_eye_presses(bool* opened) {
    if (opened != nullptr) *opened = s_eyeOpened.load();
    return s_eyePresses.load();
}

extern "C" void wq_xr_set_cine_screen(bool on) {
    if (s_cineScreen.exchange(on) != on)
        xrlog("cutscene on the giant screen in 3D (cine_only): %s", on ? "on" : "over, the mode as it was");
}

extern "C" void wq_xr_set_intro_flat(bool flat) {
    if (s_introFlat.exchange(flat) != flat)
        xrlog("the title screen: %s", flat ? "the flat giant screen, no 3D (intro_2d; xr.ini unchanged)"
                                                 : "over, the mode and the 3D as they were");
}

extern "C" void wq_xr_menu_state(bool open, float width, float height, bool hovered) {
    s_menuOpen.store(open);
    s_menuW.store(width);
    s_menuH.store(height);
    s_menuHovered.store(hovered);
}

extern "C" bool wq_xr_focused(void) { return s_focusedShared.load(); }
extern "C" void wq_xr_set_aim_invert(bool on) { s_aimInvert.store(on); }

// 2.5 (gpu_gate): from the game's thread before a new frame: while the headset waits for the GPU to finish a frame it
// took, a frame drawn now would be replaced before it is shown (the GPU's work thrown away, a skipped frame): wait for
// it, up to gpu_gate_ms. Returns the ms waited.
extern "C" float wq_xr_gpu_gate(void) {
    bool on;
    float maxMs;
    {
        std::lock_guard lock{s_shared};
        if (!s_sharedRunning) return 0.0f;
        on = s_sharedSettings.gpuGate;
        maxMs = s_sharedSettings.gpuGateMs;
    }
    if (!on || !s_focusedShared.load()) return 0.0f;
    int fd;
    {
        std::lock_guard lock{s_gateLock};
        fd = s_gateFd >= 0 ? dup(s_gateFd) : -1;
    }
    if (fd < 0) return 0.0f;
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, 0) > 0) {  // done already
        close(fd);
        return 0.0f;
    }
    const uint64_t t0 = monotonicNs();
    const int r = poll(&p, 1, int(maxMs + 0.5f));
    close(fd);
    const uint64_t dt = monotonicNs() - t0;
    s_gateWaits.fetch_add(1);
    s_gateWaitNs.fetch_add(dt);
    if (r == 0) s_gateTimeouts.fetch_add(1);
    return float(double(dt) / 1e6);
}

extern "C" bool wq_xr_head(WqXrHead* out) {
    std::lock_guard lock{s_shared};
    if (!s_sharedRunning) return false;
    const HeadSnap& latest = s_heads[(s_nextTag - 1) % kHeadHistory];
    if (latest.head.tag == 0) return false;
    *out = latest.head;
    return true;
}

extern "C" void wq_xr_set_frame_view(uint32_t tag, bool window, const float* tangents) {
    std::lock_guard lock{s_shared};
    HeadSnap& h = s_heads[tag % kHeadHistory];
    if (tag == 0 || h.head.tag != tag) return;
    h.windowFrame = window;
    // (the settings the game drew this frame with: wq_xr_table reads the same, under the same lock)
    h.windowMask = window && !s_sharedSettings.immersive;
    h.windowAt = windowPose(s_sharedSettings);
    h.windowHalf[0] = 0.5f * s_sharedSettings.windowWidth;
    h.windowHalf[1] = 0.5f * s_sharedSettings.windowWidth * 9.0f / 16.0f;
    h.fitted = tangents != nullptr;
    if (tangents != nullptr) memcpy(h.fit, tangents, sizeof h.fit);
}

extern "C" void wq_xr_table(WqXrTable* out) {
    std::lock_guard lock{s_shared};
    const Settings& st = s_sharedSettings;
    out->diorama = st.diorama && s_sharedRunning;
    out->sphere = st.sphere;
    out->width = st.tableWidth;
    out->depth = st.tableDepth;
    out->span = st.tableSpan;
    out->distance = st.tableDistance;
    out->height = st.tableHeight;
    out->fade = st.tableFade;
    out->followYaw = st.tableFollowYaw;
    out->x = st.tableX;
    out->yaw = st.tableYaw * 0.0174532925f;
    out->autoScreen = st.autoScreen;
    out->cineScreen = st.cineScreen;
    out->birdsFree = st.birdsFree;
    out->birdRange = st.birdRange;
    out->ambient = st.ambient && !st.diorama && s_sharedRunning;  // the screen and the window
    out->ambientRange = st.ambientRange;
    out->ambientFocus = st.stereoFocus;
    out->ambientTestLink = st.ambientTestLink;
    out->ambientMask = st.ambientMask;
    out->ambientMove[0] = st.ambientX;
    out->ambientMove[1] = st.ambientY;
    out->ambientMove[2] = st.ambientZ;
    out->ambientMove[3] = st.ambientYaw * 0.0174532925f;
    out->ambientScale = st.ambientScale;
    out->ambientWorld = st.ambientWorld;
    out->roofOpen = st.roofOpen;
    out->ambientFlowers = st.ambientFlowers;
    out->immersive = st.immersive;
    out->immersiveLink = st.immersiveLink;
    out->immersiveDepth = st.immersiveDepth;
    out->immersiveLift = st.immersiveLift;
    out->screenX = st.screenX;
    out->screenY = st.height;
    out->screenDistance = st.distance;
    out->screenYaw = st.screenYaw * 0.0174532925f;
    out->screenWidth = st.width;
    out->screenCamDepth = st.screenCamDepth;
    out->window = st.window && s_sharedRunning;
    out->windowWidth = st.windowWidth;
    out->windowHeight = st.windowWidth * 9.0f / 16.0f;
    out->windowX = st.windowX;
    out->windowY = st.windowHeight;
    out->windowDistance = st.windowDistance;
    out->windowYaw = st.windowYaw * 0.0174532925f;
    out->windowScale = st.windowScale;
    out->windowLift = st.windowLift;
    out->windowDepth = st.windowDepth;
    out->windowPopout = st.windowPopoutOn ? st.windowPopout : 0.0f;
    out->specialScenes = st.specialScenes;
    out->specialWindow = st.specialWindow;
    out->specialZoom = st.specialZoom;
    out->talkZoom = st.talkZoomOn ? st.talkZoom : 0.0f;
    out->seeThroughRadius = st.seeThroughOn ? st.seeThroughRadius : 0.0f;
    out->windowDrawDistance = st.windowDrawDistance;
    out->npcDrawDistance = st.npcDrawDistance;
    out->vegAdaptive = st.vegAdaptive;
    out->vegMin = st.vegMin;
    out->vegMax = std::max(st.vegMax, st.vegMin);
    out->palmDrawDistance = st.palmDrawDistance;
    out->dynres = st.dynres;
    // the high threshold kept over the low one (a dead band of 1 fps at least)
    out->dynresLowFps = st.dynresLowFps;
    out->dynresHighFps = std::max(st.dynresHighFps, std::min(st.dynresLowFps + 1.0f, 30.0f));
    out->dynresMin = st.dynresMin;
    out->dynresDownS = st.dynresDownS;
    out->dynresUpS = st.dynresUpS;
    // two steps only under the low threshold
    out->dynresDrop2Fps = std::min(st.dynresDrop2Fps, st.dynresLowFps);
    out->dynresFloorLines = st.dynresFloorLines;
    out->thermalDynres = st.thermalDynres;
    // the low threshold kept under the high one (a dead band of 0.05 at least)
    out->thermalHeadroomHigh = st.thermalHeadroomHigh;
    out->thermalHeadroomLow = std::min(st.thermalHeadroomLow, st.thermalHeadroomHigh - 0.05f);
    out->thermalMin = st.thermalMin;
    out->windowDepthSpecial = st.windowDepthSpecial;
    out->windowPopoutSpecial = st.windowPopoutSpecial;
    out->windowFade = st.windowFade;
    out->intro2d = st.intro2d;
}

extern "C" bool wq_xr_paused(void) { return s_paused.load(); }
extern "C" float wq_xr_gpu_busy(void) { return s_gpuBusy.load(std::memory_order_relaxed); }
extern "C" uint32_t wq_xr_frames_lost(void) { return s_framesLost.load(std::memory_order_relaxed); }
extern "C" uint32_t wq_xr_frames_shown(void) { return s_framesShown.load(std::memory_order_relaxed); }

extern "C" bool wq_xr_start(void) {
    const char* e = getenv("WQ_XR");
    if (e && !strcmp(e, "0")) {
        xrlog("off (WQ_XR=0)");
        return false;
    }
    if (const char* dir = SDL_GetAndroidExternalStoragePath()) {
        snprintf(s.settingsPath, sizeof s.settingsPath, "%s/user", dir);
        mkdir(s.settingsPath, 0755);
        snprintf(s.settingsPath, sizeof s.settingsPath, "%s/user/xr.ini", dir);
    }
    if (!initInstance()) {
        xrlog("no OpenXR headset; the game stays in its window");
        if (s.instance) xrDestroyInstance(s.instance);
        s.instance = XR_NULL_HANDLE;
        return false;
    }
    readSettings(true);
    // The internal resolution in the headset (pc_main.cpp applyFrameBufferScale reads COS_FB_SCALE
    // after aurora_initialize), the mode's (activeResolution), unless the player chose one (the options
    // menu's settings.ini, or the environment): the headset's window is large, and stereo draws every
    // frame twice. Later mode and 3D changes: pc_menu.cpp syncVrResolution.
    int lines = activeResolution(s.settings);
    if (s.settings.window) {
        lines = windowLinesOf(s.settings, lines, 0);
        s_windowLines.store(lines);
    }
    if (lines > 0 && getenv("COS_FB_SCALE") == nullptr) {
        char scale[32];
        snprintf(scale, sizeof scale, "%.4f", lines / 480.0);
        setenv("COS_FB_SCALE", scale, 1);
        xrlog("internal resolution: %d lines, %s (COS_FB_SCALE=%s)", lines, activeResolutionKey(s.settings), scale);
    }
    // The Touch controllers also appear to Android as a gamepad (vendor 0x2833, product 0x0160 or 0x13A0) that
    // sends nothing useful in VR; the virtual gamepad stands in for them.
    SDL_SetHint(SDL_HINT_JOYSTICK_BLACKLIST_DEVICES, "0x2833/0x0160,0x2833/0x13A0");
    std::thread(threadMain).detach();
    xrlog("headset layer started");
    return true;
}
