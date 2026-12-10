// WakerQuest's headset layer (wq_xr.cpp): the game on a giant screen in the Meta Quest through
// OpenXR, or as a diorama on a table in the room, and the Touch controllers as a GameCube controller.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Called once before aurora_initialize. When an OpenXR runtime has a headset, it starts the layer's
// thread and returns true: from then on Aurora draws into the layer's buffers (include/aurora/xr.h)
// while the session runs. Otherwise false, and the game stays in its window. WQ_XR=0 turns it off.
bool wq_xr_start(void);

// The diorama (native/src/pc/game_hooks/pc_vr_diorama.cpp), any thread.
typedef struct WqXrHead {
    uint32_t tag;   // names this pose for aurora_xr_set_frame_info; 0 = none yet
    float pos[3];   // the eyes' midpoint in the LOCAL space (metres)
    float rot[4];   // the head's orientation, a quaternion (x, y, z, w)
    float ipd;      // the distance between the eyes (metres)
    // the frustum both eyes' pictures are drawn with, as tangents from each eye (left and down < 0)
    float tanLeft, tanRight, tanDown, tanUp;
    // the room's floor in the LOCAL space (metres, y; the STAGE space's origin), when the runtime knows it
    bool floorValid;
    float floorY;
} WqXrHead;

typedef struct WqXrTable {
    bool diorama;    // xr.ini mode = maqueta (and the session runs); false for the window
    bool sphere;     // the bubble (shape = esfera): a sphere of diameter `width`; else the table (a box)
    float width;     // the bubble's diameter, or the table's metres across (x) and deep (z)
    float depth;
    float span;      // metres of the game's world across the table's width
    float distance;  // the table's middle in front of the eyes at the start (metres)
    float height;    // its top below the eyes (metres)
    float fade;      // the edges' fade (metres)
    bool followYaw;  // the world turns with the game camera (else it keeps its first heading)
    float x;         // metres to the right of straight ahead (moved with the right grip)
    float yaw;       // radians the world is turned by the right grip
    bool autoScreen; // the game's first-person views (telescope, aiming...) on the giant screen
    bool cineScreen; // and its cutscenes
    bool birdsFree;  // the flying birds drawn around the room, outside the bubble
    float birdRange; // how far: radii of the bubble from its middle
    bool ambient;        // mode = pantalla, ambient 1: the game's ambience also outside the screen
    float ambientRange;  // metres from the screen's edge where it has faded out
    float ambientFocus;  // the game's units that lie on the screen's plane (stereo_focus)
    bool ambientTestLink;  // the test's actor: Link (else the nearest seagull)
    bool ambientMask;      // hidden where the screen is (false: over it too)
    float ambientMove[4];  // the screen's ambience moved: metres in the room (x, y, z), radians about the
                           // vertical through the screen's middle
    float ambientScale;    // and sized about the screen's middle
    bool ambientWorld;     // anchored in the room around Link (else the game camera's view)
    // the giant screen in the room (LOCAL space): its middle, its turn about the vertical (radians,
    // positive to the left) and its width (metres)
    float screenX, screenY, screenDistance, screenYaw, screenWidth;
    float screenCamDepth;  // the game camera moved along its view on it (metres of the game; more: closer)
    // the window (mode = ventana): the world at its own scale seen through a rectangle in the room, the
    // game camera's eye in front of it looking through it, each eye looking through it from where it is
    bool window;
    float windowWidth, windowHeight;  // the rectangle (metres; 16:9)
    float windowX, windowY;           // its middle: to the right of straight ahead, above eye height
    float windowDistance;             // in front of the eyes at the start
    float windowYaw;                  // radians, turned about the vertical (positive to the left)
    float windowScale;                // the game's metres per metre of the room (1 = real size)
    float windowLift;                 // the game camera raised in the window (metres of the room; < 0 lowered)
    float windowDepth;                // the game camera's eye this far in front of the window (metres)
    float windowPopout;               // what may come out toward the player (metres; 0 = nothing)
    float windowFade;                 // the edges' fade (metres)
    // the special scenes (special_scenes): some cutscenes (the Helmaroc King on Outset) through the
    // window in any mode, at the world's own size, the camera this deep and this much coming out
    bool specialScenes;
    float windowDepthSpecial, windowPopoutSpecial;
    // in the bubble the special scene closes in on its subject (specialZoom of the span) unless
    // specialWindow (the window, as above)
    bool specialWindow;
    float specialZoom;
    float talkZoom;            // cutscenes and dialogues: the bubble's span times this (0 = off)
    float seeThroughRadius;    // Link seen through what is in front of him: the game's metres (0 = off)
    bool roofOpen;             // roof_open: the game tells wq_sky.cpp its weather
    bool ambientFlowers;       // ambient_flowers: the flowers on the game's screen, fixed in the room
    // the immersive mode (mode = inmersivo, 1.4; window is true with it): Link's height in metres, the camera
    // moved forward and raised (metres of the room)
    bool immersive;
    float immersiveLink, immersiveDepth, immersiveLift;
    float windowDrawDistance;  // the window: the game's metres drawn at scale 1 (the horizon)
    float npcDrawDistance;     // the characters drawn within the game's metres from Link, every mode (0 = all)
    // the vegetation's adaptive draw distance (xr.ini vegetation_*, pc_veg_distance.cpp): on; the
    // nearest it may go under load and the top (the game's metres from Link)
    bool vegAdaptive;
    float vegMin, vegMax;
    float palmDrawDistance;  // the palms always within the game's metres from Link (0 = as the game)
    // the dynamic resolution (xr.ini dynres, pc_vr_dynres.cpp): on; the fps under which it goes down
    // (3 s) and that it must hold to go up (10 s), for 30 fps; the lowest fraction of the mode's lines
    bool dynres;
    float dynresLowFps, dynresHighFps, dynresMin;
    // the seconds under the low fps for a step down and over the high one for a step up, and the fps
    // under which a step down is two
    float dynresDownS, dynresUpS, dynresDrop2Fps;
    // 2.4.1: the lowest lines it may go to when dynres_min of the mode's are more (xr.ini dynres_floor_lines)
    int dynresFloorLines;
    // the thermal cap on the same lines (xr.ini thermal_dynres, pc_vr_dynres.cpp; on by default, with or
    // without dynres): on; the thermal headroom over which it goes down and under which it may come back
    // up (1 = severe throttling), and the lowest fraction of the mode's lines it may go to
    bool thermalDynres;
    float thermalHeadroomHigh, thermalHeadroomLow, thermalMin;
    // the title screen (xr.ini intro_2d): on the giant screen, flat, whatever the mode, while it shows
    bool intro2d;
} WqXrTable;

// 1.5: the session stopped without the app ending (the headset taken off, a system dialog over it): the
// game waits while true (pc_frame.cpp), until the session runs again. Any thread.
bool wq_xr_paused(void);

// The latest head pose and frustum (false while the session does not run).
bool wq_xr_head(WqXrHead* out);
void wq_xr_table(WqXrTable* out);
// The GPU's load, for pc_veg_distance.cpp: its busy percentage over about the last quarter second (the
// runtime's XR_META_performance_metrics, else the kernel's kgsl counter), -1 when neither answers; and
// the Aurora frames the headset never showed so far (replaced by a newer one first: frames lost). Any
// thread.
float wq_xr_gpu_busy(void);
uint32_t wq_xr_frames_lost(void);
// The Aurora frames the headset has shown so far (copied once Aurora's GPU finished them): their rate is
// the frame rate the player sees (pc_vr_dynres.cpp), whatever the game's own. Any thread.
uint32_t wq_xr_frames_shown(void);
// The game, with each frame drawn for head pose `tag` (before aurora_xr_set_frame_info): whether it is a
// window's frame (the window mode's, or a special scene's: the HUD over the window) and the frustum it
// drew both eyes with when not the head's (tangents left, right, down, up, as WqXrHead's; the window's
// fitted one), or NULL for the head's. The XR layer composites the frame with the same.
void wq_xr_set_frame_view(uint32_t tag, bool window, const float* tangents);
// The options menu's "Realidad virtual" page (pc_menu.cpp): sets one xr.ini key (its line replaced,
// or added) and has the layer read the file again. Any thread.
void wq_xr_set(const char* key, const char* value);
// The model, the window and the giant screen back where xr.ini's defaults put them (the options menu's
// Restablecer posición, as the headset panel's Recolocar). Any thread.
void wq_xr_reset_position(void);
// The Rendimiento preset in effect (xr.ini's perf_preset: "ahorro", "equilibrado", "maximo" or
// "personal"), or "" without the headset layer. Any thread.
const char* wq_xr_perf_preset(void);
// One xr.ini key's value in effect, as the file would hold it (the options menu's rows mirror it); false
// without the headset layer or for a key it does not show. Any thread.
bool wq_xr_value(const char* key, char* out, int size);
// The internal resolution (lines) of the mode in effect: window_resolution in the window (fewer lines
// as the window grows past 1.6 m, down to 648), stereo_resolution on the giant screen in 3D, resolution
// otherwise; -1 without the headset layer. base: the xr.ini key's own value. And that key (the options
// menu's Resolucion row sets it). The game thread, every frame.
int wq_xr_resolution(int* base);
const char* wq_xr_resolution_key(void);
// 2.5 (xr.ini eye_aspect): the shape (width / height) the game's buffer should have now, 0 for the window's:
// the head's frustum's in the immersive mode and the model. windowAspect: the game window's (its 2D's shape).
// The game thread, every frame.
float wq_xr_eye_aspect(float windowAspect);
// 2.5: the session has the input focus (XR_SESSION_STATE_FOCUSED): false while the system's menu is over the game, the
// headset is being taken off or the game is ending. Any thread.
bool wq_xr_focused(void);
// 2.5: COS_AIM_INVERT_Y for the window's edges' turn (its stick's sign)
void wq_xr_set_aim_invert(bool on);
// 2.5 (gpu_gate): the game's thread before a new frame: waits while the headset waits for the GPU (see wq_xr.cpp)
float wq_xr_gpu_gate(void);
// The diorama (pc_vr_diorama.cpp), every frame: the game camera's heading in the room (radians, 0 =
// straight ahead, positive to the right), so the left stick can be turned to the player's view.
// rotate: the player controls Link freely (no options menu, pause menu or event): only then is the
// stick turned. dialogue: a message box is open (shown on its own panel above the model).
void wq_xr_set_camera_heading(float heading, bool rotate, bool dialogue);
// The game, every frame (pc_vr_diorama.cpp): an event (a cutscene) runs.
void wq_xr_set_cinematic(bool cinematic);
// The game, every frame (pc_vr_diorama.cpp, 1.1.3): a cutscene or a dialogue (the giant screen's 3D keeps
// everything behind its plane meanwhile), the Helmaroc King's demo (coming out instead), and the
// view depth of the nearest character the camera sees (game units, 0 none).
void wq_xr_set_scene_3d(bool scene, bool king, float nearest);
// The game, every frame (pc_vr_diorama.cpp): a special scene plays, drawn through the window whatever the
// mode (its frames are window frames: the HUD over the window, the room around it).
void wq_xr_set_special(bool special);
// The game, every frame (pc_vr_diorama.cpp): the bubble closes in on who talks (a cutscene or a
// dialogue, talk_zoom): the game's 2D on a larger panel beside it meanwhile (talk_screen).
void wq_xr_set_talk(bool talk);
// The game, every frame (pc_vr_diorama.cpp): the title screen shows on the giant screen, flat (intro_2d):
// the layer shows the screen with no 3D meanwhile and the grips hold the screen; the mode in xr.ini stays
// as it is (nothing is written), and comes back when it ends.
void wq_xr_set_intro_flat(bool flat);
// The game, every frame (pc_vr_diorama.cpp, 1.1.8): a real cutscene shows on the giant screen in 3D whatever the
// mode (cine_only): its resolution, the grips and the 3D are the screen's meanwhile; xr.ini unchanged.
void wq_xr_set_cine_screen(bool on);
// The immersive mode's laser (1.3.4): the right hand's ray in the room, as of the last frame (false: none); and from
// the game, every frame, whether it is shown and how long it is (metres).
bool wq_xr_laser_ray(float* origin, float* direction);
void wq_xr_set_laser(bool on, float length);
// The game, every frame (pc_vr_diorama.cpp, 1.2.1): the bow is aimed with the giant screen shown: its 3D at
// bow_stereo_strength meanwhile, and the grips and the right stick hold the screen and set that depth.
void wq_xr_set_bow_screen(bool on);
// The game, every frame with roof_open (pc_vr_diorama.cpp, 1.2.3; wq_sky.cpp): the sky of the open roof. colors:
// sky, horizon, clouds and sea as 4 x RGB, 0-255 (NULL keeps them); storm 0-1, the lightning's flash 0-1, the
// clock in degrees (15 an hour). NULL and a negative storm: not outdoors, all as it was but the lightning.
void wq_xr_set_weather(const float* colors, float storm, float flash, float daytime);
// The open roof's sea (1.2.12): every frame outdoors, the colour of the game's sea (RGB, 0-255).
void wq_xr_set_sea_color(const float* color);
// 1.6: the eye switch over the giant screen and the window, which opens and closes the roof (roof_open). The game
// thread (pc_vr_diorama.cpp), once: one frame of its picture, 0 open to 3 closed, as RGBA8 (w x h, rows from the
// top); the layer copies it and shows it on its quad (until then, and without the game's, a generic button).
void wq_xr_set_eye_texture(int frame, const uint8_t* rgba, int w, int h);
// The eye's presses so far (the layer adds one each time the right hand's trigger presses it), and whether the
// last one opened the roof: the game thread compares it every frame and plays the switch's sounds.
int wq_xr_eye_presses(bool* opened);
// The options menu (pc_menu.cpp), every frame: open, ImGui's display size (the pointer's coordinates)
// and whether the pointer is over something it can press.
void wq_xr_menu_state(bool open, float width, float height, bool hovered);

// The headset's settings panel (wq_panel.cpp) and the game's settings (pc_settings), on the game thread
// every frame (pc_vr_panel_frame): the game keys the panel shows (NULL-terminated), the value of each,
// the changes made on the panel to apply, and its state: 1 open (the game waits), 2 the game's full
// options menu was asked for (once).
const char* const* wq_xr_panel_game_keys(void);
void wq_xr_panel_game_value(const char* key, const char* value);
bool wq_xr_panel_take_change(char* key, int keySize, char* value, int valueSize);
int wq_xr_panel_flags(void);

#ifdef __cplusplus
}
#endif
