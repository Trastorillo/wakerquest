// The diorama in the Meta Quest (pc_vr.h): the world as a scaled-down model on a table in the room,
// after Sunshine Quest's gx_vr.cpp (itself after GalaxyQuest's vr_rig.cpp).
//
// - The rig: a pivot follows Link (dead zones along the ground and up and down, so walking and jumps
//   do not drag the table around) and the world's heading follows the game camera's yaw, smoothly,
//   so the stick still means "away from the camera". Stage space is the headset's LOCAL space
//   (metres); the pivot lands at the table's middle, table_distance in front of the eyes and
//   table_height below them, and table_span metres of the game's world cross the table's width.
// - The draws: the painter's world block (pc_vr_view_begin/_end around m_Do_graphic.cpp's camera
//   block) records Aurora's view delta (patch 0019) with C = V_head * Stage * World * V_game^-1, which
//   turns the game camera's view space (baked into every draw's matrices) into the head's, and the
//   projection swapped for one frustum that holds both eyes' (the XR layer's, WqXrHead). Each eye is
//   the head moved by half the distance between the eyes: a constant clip-space shift (Aurora patch
//   0025, aurora_xr_set_eye_shift). The frame carries the pose it was drawn for (the XR layer's tag,
//   aurora_xr_set_frame_info), so the XR layer shows it as a projection layer for that pose and the
//   compositor reprojects the head's moves since.
// - Draws with other projections (the 2D, the HUD, the menus' models) are drawn as before. The sun,
//   the stars and the sky's clouds (built around the camera's eye) are left out.
// - The window (mode = ventana, windowBegin): the same frames, without the rig: the world at its own
//   size behind a rectangle in the room, the game camera's eye a little in front of it (on the player's
//   side) looking through it, each eye looking through it from where it is (the eyes' mask as a portal,
//   Aurora patch 0030), what is between the camera and the window coming out of it.
// Phase 1: no cut at the table's edges and no culling from the head yet; the HUD stays in the picture.
#include "d/dolzel.h" // IWYU pragma: keep
#include "pc/pc_vr.h"
#include "pc/pc_controls.h"

#if defined(__ANDROID__)

#include "pc/pc_harness.h"
#include "pc/pc_settings.h"
#include "pc_internal.h"

#include "d/d_com_inf_game.h"
#include "f_op/f_op_actor.h"
#include "f_op/f_op_view.h"
#include "f_op/f_op_actor_iter.h"
#include "f_op/f_op_actor_mng.h"
#include "JSystem/J3DGraphAnimator/J3DModel.h"
#include "JSystem/J3DGraphAnimator/J3DModelData.h"
#include "JSystem/J3DGraphBase/J3DSys.h"
#include "JSystem/J3DGraphBase/J3DPacket.h"
#include "JSystem/J3DGraphBase/J3DMaterial.h"
#include "JSystem/J3DGraphBase/J3DShape.h"
#include "SSystem/SComponent/c_counter.h"
#include "JSystem/JParticle/JPAEmitter.h"
#include "JSystem/JParticle/JPAEmitterManager.h"
#include "d/d_particle.h"
#include "d/d_particle_name.h"
#include "pc/game_hooks.h"
#include "d/d_kankyo.h"
#include "d/d_kankyo_wether.h"
#include "d/d_meter.h"
#include "m_Do/m_Do_lib.h"
// 1.6: the eye switch (eyeswitch below)
#include "JSystem/J3DGraphAnimator/J3DAnimation.h"
#include "JSystem/J3DGraphBase/J3DTexture.h"
#include "JSystem/JUtility/JUTTexture.h"
#include "SSystem/SComponent/c_phase.h"
#include "m_Do/m_Do_audio.h"
#include "res/Object/Hys.h"

#include <algorithm>

#include <aurora/xr.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/mtx.h>

#include "wq_xr.h"

#include <cmath>
#include <cstring>
#include <vector>
#include <time.h>
#include <unistd.h>

namespace {

// 4x4 matrices, row-major like GX's Mtx: m[row][col], points are columns (x' = M x).
struct M4 {
    float m[4][4];
};

M4 identity() {
    M4 r{};
    r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.0f;
    return r;
}

M4 mul(const M4& a, const M4& b) {
    M4 r{};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a.m[i][k] * b.m[k][j];
            r.m[i][j] = s;
        }
    return r;
}

M4 fromMtx(const Mtx v) {
    M4 r = identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) r.m[i][j] = v[i][j];
    return r;
}

// the inverse of a rigid 3x4 (rotation and translation): R^T, -R^T t
M4 rigidInverse(const Mtx v) {
    M4 r = identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r.m[i][j] = v[j][i];
    for (int i = 0; i < 3; i++) r.m[i][3] = -(v[0][i] * v[0][3] + v[1][i] * v[1][3] + v[2][i] * v[2][3]);
    return r;
}

float blend(double dt, float halfLife) { return halfLife > 0.0f ? float(1.0 - std::exp2(-dt / halfLife)) : 1.0f; }

// Rig tunables (game units; Wind Waker's are about centimetres, as Sunshine's)
const float kUnitsPerMetre = 100.0f;
const float kSnapDistance = 3000.0f;   // farther: a cut, the world jumps instead of gliding
const float kFollowDeadZone = 100.0f;  // along the ground before the world follows
const float kJumpDeadZone = 350.0f;    // up and down before the world follows (jumps hold still)
const float kPosHalfLife = 0.12f, kRiseHalfLife = 0.25f, kYawHalfLife = 0.35f;
const float kNear = 0.03f, kFar = 200.0f;  // metres
const float kWindowFar = 3000.0f;          // metres at least: the window shows the world at its own size

struct State {
    bool rigValid = false;
    float pivot[3] = {0, 0, 0};
    float yaw = 0.0f;  // the world's heading, as the game camera's yaw
    uint64_t lastNs = 0;
    bool on = false;       // the delta is on in this paint
    bool skyOn = false;
    bool wasOn = false;    // for the log and aurora_xr_set_frame_info
    Mtx delta, skyDelta;
    f32 projFrom[6], projTo[6];
    uint64_t lastLogNs = 0;
    // the table, for the mask and the culling: table coordinates (x, z within +-1 over the top, y 0
    // on it, -1 at the cut below) from the world, and the scale
    bool tableValid = false;
    bool sphere = false;
    M4 tableFromWorld;
    float k = 0.0f;  // metres per game unit
    float halfX = 0.5f, halfZ = 0.35f, below = 0.175f;
    // culling: table from the current camera's view (redone when the view changes)
    Mtx cullView;
    M4 tableFromView;
    bool cullViewValid = false;
    unsigned long cullTests = 0, cullHidden = 0;
    uint64_t cullLogNs = 0;
    // the window (mode = ventana): its table space (x, y within +-1 over its rectangle, z in metres,
    // its plane at 0, +z toward the player) and, in metres, its half sizes, the head in that space, the
    // game camera's eye in front of it and what may come out of it
    bool window = false;
    float winHalfW = 0.8f, winHalfH = 0.45f;
    float winHead[3] = {0, 0, 1};
    float winDepth = 0.5f, winPopout = 1.0f;
    bool immersive = false;  // the immersive mode (mode = inmersivo): the window's frames, nothing masked
    bool immersiveMode = false;  // the mode in effect, whatever this frame draws
    bool handAimMode = false;    // 2.5: the immersive mode or the model (pc_vr_hand_aim)
    bool laserAim = false;   // aiming the bow or the boomerang there: the hand's laser aims (pc_vr_laser)
    float laserUnits = 0.0f;
    float laserAdvance = 0.0f;  // 2.5: the laser's start moved along it to the game camera's eye (game units)
    M4 worldFromRoom = identity();
    bool worldFromRoomValid = false;
    float immFwd[3] = {0.0f, 0.0f, -1.0f};  // where the head looks, in the room
    float winDrawUnits = 80000.0f;  // the window's draw distance (game units from the camera)
    unsigned long cullFarHidden = 0;
    // the bubble's focus (the talk zoom, a special scene): the pivot drawn toward `focus` and the span
    // times `focusZoom`, by focusAmt (0 following Link .. 1 on the focus), eased in and out
    float focusAmt = 0.0f;
    float focus[3] = {0, 0, 0};
    bool focusValid = false;
    float focusZoom = 1.0f;
    uint64_t focusNs = 0;
    float view[3] = {0, 0, 0};  // the pivot drawn with: the rig's, or toward the focus
};
State s;

uint64_t nowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// GXSetProjection's six perspective parameters of a 4x4 projection
void projParams(const Mtx44 p, f32 out[6]) {
    out[0] = p[0][0];
    out[1] = p[0][2];
    out[2] = p[1][1];
    out[3] = p[1][2];
    out[4] = p[2][2];
    out[5] = p[2][3];
}

// The game camera's yaw from its view matrix: the forward axis is -row 2.
float cameraYaw(const Mtx v) {
    float fx = -v[2][0], fz = -v[2][2];
    if (fx * fx + fz * fz < 1e-6f) {  // looking straight down: the picture's top
        fx = v[1][0];
        fz = v[1][2];
    }
    return std::atan2(fx, -fz);
}

// The world's axes in stage space: right, up, back for stage X, Y, Z.
void axes(float yaw, float r[3], float u[3], float b[3]) {
    const float fx = std::sin(yaw), fz = -std::cos(yaw);  // forward
    u[0] = 0, u[1] = 1, u[2] = 0;
    r[0] = -fz, r[1] = 0, r[2] = fx;  // forward x up
    b[0] = -fx, b[1] = 0, b[2] = -fz;
}

void updateRig(const cXyz& link, const Mtx view, bool followYaw) {
    const uint64_t now = nowNs();
    double dt = s.lastNs ? double(now - s.lastNs) * 1e-9 : 0.0;
    s.lastNs = now;
    const float m[3] = {link.x, link.y, link.z};
    const float camYaw = cameraYaw(view);
    const float d[3] = {m[0] - s.pivot[0], m[1] - s.pivot[1], m[2] - s.pivot[2]};
    const bool cut = !s.rigValid || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > kSnapDistance * kSnapDistance;
    if (cut) {
        memcpy(s.pivot, m, sizeof m);
        s.yaw = camYaw;
        s.rigValid = true;
        return;
    }
    if (dt > 0.25) dt = 0.25;
    const float n = std::sqrt(d[0] * d[0] + d[2] * d[2]);
    if (n > kFollowDeadZone) {
        const float k = blend(dt, kPosHalfLife) * (1.0f - kFollowDeadZone / n);
        s.pivot[0] += d[0] * k;
        s.pivot[2] += d[2] * k;
    }
    const float h = std::fabs(d[1]);
    if (h > kJumpDeadZone) s.pivot[1] += d[1] * (1.0f - kJumpDeadZone / h) * blend(dt, kPosHalfLife);
    else s.pivot[1] += d[1] * blend(dt, kRiseHalfLife) * (h / kJumpDeadZone);
    if (followYaw) {
        float dy = camYaw - s.yaw;
        while (dy > 3.14159265f) dy -= 6.28318531f;
        while (dy < -3.14159265f) dy += 6.28318531f;
        s.yaw += dy * blend(dt, kYawHalfLife);
    }
}

// The bubble's focus (the talk zoom, a special scene), every frame: `target` (or none) and the span's
// zoom while on it. The pivot glides toward it and the span shrinks over about a second (smoothstep
// of a linear ramp), the target followed with a short half-life; then back to the rig's pivot (Link).
// The rig keeps following Link meanwhile, so the way back lands on him.
const float kFocusSeconds = 1.0f, kFocusHalfLife = 0.2f;

void updateFocus(const float* target, float zoom) {
    const uint64_t now = nowNs();
    double dt = s.focusNs ? double(now - s.focusNs) * 1e-9 : 0.0;
    s.focusNs = now;
    if (dt > 0.25) dt = 0.25;
    if (target != nullptr) {
        if (!s.focusValid || s.focusAmt <= 0.0f) {
            memcpy(s.focus, target, sizeof s.focus);
        } else {
            const float k = blend(dt, kFocusHalfLife);
            for (int i = 0; i < 3; i++) s.focus[i] += (target[i] - s.focus[i]) * k;
        }
        s.focusValid = true;
        s.focusZoom = zoom;
    }
    const float want = target != nullptr ? 1.0f : 0.0f;
    const float step = float(dt) / kFocusSeconds;
    s.focusAmt = want > s.focusAmt ? std::min(want, s.focusAmt + step) : std::max(want, s.focusAmt - step);
    if (s.focusAmt <= 0.0f) s.focusValid = false;
}

// The eased focus amount (0 .. 1)
float focusEase() {
    const float a = s.focusValid ? s.focusAmt : 0.0f;
    return a * a * (3.0f - 2.0f * a);
}

// Stage from world: the world's axes scaled to metres, the pivot (s.view: the rig's, or toward the
// focus) at the table's middle.
M4 stageFromWorld(const WqXrTable& t) {
    float r[3], u[3], b[3];
    axes(s.yaw + t.yaw, r, u, b);  // the grip's turn on top of the camera's heading
    const float k = t.width / (t.span * kUnitsPerMetre);  // metres per game unit
    M4 m = identity();
    for (int c = 0; c < 3; c++) {
        m.m[0][c] = r[c] * k;
        m.m[1][c] = u[c] * k;
        m.m[2][c] = b[c] * k;
    }
    const float anchor[3] = {t.x, -t.height, -t.distance};
    for (int row = 0; row < 3; row++)
        m.m[row][3] = anchor[row] - (m.m[row][0] * s.view[0] + m.m[row][1] * s.view[1] + m.m[row][2] * s.view[2]);
    return m;
}

// Head from stage: the inverse of the head's pose (quaternion and position in LOCAL space).
M4 headFromStage(const WqXrHead& h) {
    const float x = h.rot[0], y = h.rot[1], z = h.rot[2], w = h.rot[3];
    const float R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                           {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                           {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    M4 m = identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m.m[i][j] = R[j][i];  // R^T
    for (int i = 0; i < 3; i++)
        m.m[i][3] = -(R[0][i] * h.pos[0] + R[1][i] * h.pos[1] + R[2][i] * h.pos[2]);
    return m;
}

void toMtx(const M4& a, Mtx out) {
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) out[i][j] = a.m[i][j];
}

// Table from stage: its middle at the anchor (table_distance ahead, table_height below the eyes).
M4 tableFromStage(const WqXrTable& t) {
    M4 m = identity();
    if (t.sphere) {
        // the bubble: radius 1 around its middle, 0.35 radii above Link
        const float r = 0.5f * t.width;
        m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f / r;
        m.m[0][3] = -t.x / r;
        m.m[1][3] = (t.height - 0.35f * r) / r;
        m.m[2][3] = t.distance / r;
        return m;
    }
    m.m[0][0] = 1.0f / s.halfX;
    m.m[0][3] = -t.x / s.halfX;
    m.m[1][1] = 1.0f / s.below;
    m.m[1][3] = t.height / s.below;
    m.m[2][2] = 1.0f / s.halfZ;
    m.m[2][3] = t.distance / s.halfZ;
    return m;
}

// Stage from head: the head's pose (the inverse of headFromStage)
M4 stageFromHead(const WqXrHead& h) {
    const float x = h.rot[0], y = h.rot[1], z = h.rot[2], w = h.rot[3];
    M4 m = identity();
    const float R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                           {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                           {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) m.m[i][j] = R[i][j];
        m.m[i][3] = h.pos[i];
    }
    return m;
}

void xform(const M4& a, const float p[3], float out[3]) {
    for (int r = 0; r < 3; r++) out[r] = a.m[r][0] * p[0] + a.m[r][1] * p[1] + a.m[r][2] * p[2] + a.m[r][3];
}

// The window (mode = ventana): a rectangle in the room (its pose: windowX, windowY, -windowDistance,
// turned windowYaw about the vertical) the world is seen through at its own size (windowScale of the
// game's metres per metre). The game camera's eye sits windowDepth in front of the window's middle (on
// the player's side), looking through it (the camera's view space looks down -z, as the window's own
// space away from the player): Room from the game camera's view = WindowPose * T(0, 0, depth) * S(k), k
// metres per game unit. What the camera sees nearer than depth lies in front of the window (it comes
// out); what is behind the camera, past z = depth, is never shown. With the stage being the room
// (LOCAL), C = V_head * that: no rig, the camera's moves are the world's.
M4 roomFromWindow(const WqXrTable& t) {
    const float c = std::cos(t.windowYaw), sn = std::sin(t.windowYaw);
    M4 m = identity();
    m.m[0][0] = c, m.m[0][2] = sn;
    m.m[2][0] = -sn, m.m[2][2] = c;
    m.m[0][3] = t.windowX;
    m.m[1][3] = t.windowY;
    m.m[2][3] = -t.windowDistance;
    return m;
}

// window_lift (1.1.1, grips + left stick): the game camera raised by that many metres of the room, along
// the window's up: the world drawn lower in it by as much (the window stays where it is).
M4 roomFromCameraView(const WqXrTable& t, float k) {
    M4 back = identity();
    back.m[1][3] = -t.windowLift;
    back.m[2][3] = t.windowDepth;
    M4 scale = identity();
    scale.m[0][0] = scale.m[1][1] = scale.m[2][2] = k;
    return mul(mul(roomFromWindow(t), back), scale);
}

// The window's table space from the room: the window's pose undone, x and y over its half sizes.
M4 windowTableFromRoom(const WqXrTable& t) {
    const M4 pose = roomFromWindow(t);
    M4 inv = identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) inv.m[i][j] = pose.m[j][i];
    for (int i = 0; i < 3; i++)
        inv.m[i][3] = -(pose.m[0][i] * pose.m[0][3] + pose.m[1][i] * pose.m[1][3] + pose.m[2][i] * pose.m[2][3]);
    M4 scale = identity();
    scale.m[0][0] = 1.0f / (0.5f * t.windowWidth);
    scale.m[1][1] = 1.0f / (0.5f * t.windowHeight);
    return mul(scale, inv);
}

// A sphere (the window's table space, radius in metres) against what the window shows, conservatively
// (a margin for the head moving before the frame is shown): behind the plane, the four planes through
// the head and the window's edges; in front, the pop-out's volume (a half cylinder standing on the
// window: its width across, the pop-out toward the player, its height). Nothing beyond the pop-out, nor
// behind the camera, comes out. 1 culled, 0 drawn.
const float kWindowCameraGap = 0.02f;  // m: the pop-out stops this short of the game camera's eye

int cullWindow(const float t[3], float r) {
    const float margin = 0.25f;
    const float p[3] = {t[0] * s.winHalfW, t[1] * s.winHalfH, t[2]};  // metres
    if (s.immersive) {
        // all around the player: only what is well behind the head is left out (it may turn before it shows)
        const float along = (p[0] - s.winHead[0]) * s.immFwd[0] + (p[1] - s.winHead[1]) * s.immFwd[1] +
                            (p[2] - s.winHead[2]) * s.immFwd[2];
        return along < -r - 2.0f ? 1 : 0;
    }
    const float* e = s.winHead;
    bool seen = false;
    if (p[2] - r < 0.0f) {
        if (e[2] < 0.05f) {
            seen = true;  // the head at (or through) the window's plane: no test
        } else {
            seen = true;
            const float half[2] = {s.winHalfW + margin, s.winHalfH + margin};
            for (int axis = 0; axis < 2 && seen; axis++)
                for (int side = -1; side <= 1 && seen; side += 2) {
                    // the plane through the head and the edge at side * half (along the other axis):
                    // outward normal (side * e.z, side * (side * half - e)) in (axis, z)
                    const float edge = side * half[axis];
                    const float nx = side * e[2], nz = side * (edge - e[axis]);
                    const float len = std::sqrt(nx * nx + nz * nz);
                    if (len < 1e-6f) continue;
                    const float dist = (nx * (p[axis] - edge) + nz * p[2]) / len;
                    if (dist > r) seen = false;
                }
        }
    }
    const float popout = std::min(s.winPopout, s.winDepth - kWindowCameraGap);
    if (!seen && popout > 0.0f && p[2] + r >= 0.0f && p[2] - r <= popout) {
        // the half cylinder grown by the sphere and the margin, from the sphere's middle
        const float ax = s.winHalfW + r + margin, az = popout + r + margin;
        const float x = p[0] / ax, z = std::max(p[2], 0.0f) / az;
        seen = x * x + z * z <= 1.0f && std::fabs(p[1]) - r <= s.winHalfH + margin;
    }
    return seen ? 0 : 1;
}

// The culling's table from the current camera view (dComIfGd_getView, set by camera_draw before the
// actors draw), false when the diorama is off.
bool cullSetup() {
    if (!s.tableValid) return false;
    view_class* view = dComIfGd_getView();
    if (view == nullptr) return false;
    if (!s.cullViewValid || memcmp(s.cullView, view->mViewMtx, sizeof(Mtx)) != 0) {
        memcpy(s.cullView, view->mViewMtx, sizeof(Mtx));
        s.tableFromView = mul(s.tableFromWorld, rigidInverse(view->mViewMtx));
        s.cullViewValid = true;
    }
    return true;
}

// The birds flying around the room (birds_free): the seagulls, the small birds, the Kargarocs, the
// Peahats, the Keese... within bird_range table radii, each a sphere in the table's space (radius from
// its size) that the eyes' mask keeps outside the table (Aurora patch 0029) and the culling draws.
struct Birds {
    float t[AURORA_XR_FREE_SPHERES][4];
    int n = 0;
    float range = 3.0f;
};
Birds sBirds;

int collectBird(void* actor, void*) {
    fopAc_ac_c* ac = (fopAc_ac_c*)actor;
    float size;  // game units around its middle
    switch (fopAcM_GetName(ac)) {
    case fpcNm_KAMOME_e:
    case fpcNm_DEMO_KMM_e:
    case fpcNm_KT_e:
    case fpcNm_WBIRD_e:
    case fpcNm_KI_e: size = 150.0f; break;
    case fpcNm_PH_e: size = 250.0f; break;
    case fpcNm_BB_e:
    case fpcNm_DK_e: size = 450.0f; break;
    default: return 1;
    }
    if (sBirds.n >= AURORA_XR_FREE_SPHERES) return 1;
    const float p[3] = {ac->current.pos.x, ac->current.pos.y, ac->current.pos.z};
    float t[3];
    xform(s.tableFromWorld, p, t);
    if (std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]) > sBirds.range) return 1;
    float* b = sBirds.t[sBirds.n++];
    b[0] = t[0], b[1] = t[1], b[2] = t[2];
    b[3] = size * s.k / s.halfX;
    return 1;
}

// The room's ambience (ambient, mode = pantalla; wakerquest-files/ambiente-plan.md): the game's own
// ambient actors (the seagulls, the crabs, the small birds, the fireflies), its wind lines and seagull
// emitters and its rain, drawn a second time outside the giant screen, in the room. The screen is seen
// as a window from a point in front of it where its picture matches the game camera's (the frustum's
// height across the screen's), the camera's view space scaled so that what is ambient_focus game units
// away lies on the screen's plane: what is out of the camera's frame is in the room around the screen,
// where it would be. Aurora (patch 0034) draws those draws for each eye and hides them where the
// screen is, fading them out away from it. Step 2: one seagull (the nearest to Link) as a test.
struct Ambient {
    unsigned n[8] = {};  // KAMOME (and KAMOME2, the same process here), DEMO_KMM, KN, KT, FF; [7] NH
    uint64_t lastLogNs = 0;
    bool on = false;      // this frame's painter draws the ambience (pc_vr_ambient_draw)
    bool flowers = false;  // and the room's flowers
    bool wasOn = false;
    Mtx delta;            // the game camera's view space to the head's
    f32 projFrom[6], projTo[6];
    // the packets taken from the ambient actor's draw (J3DJoint::entryIn), for one game frame
    struct Rec {
        J3DMatPacket* mat;
        J3DShapePacket* shape;
        const void* actor;  // its actor
    };
    Rec rec[512];  // Link's models hold many, and the characters'
    int recN = 0;
    u32 recFrame = 0;
    const fopAc_ac_c* best = nullptr;  // the nearest seagull to Link (the log's)
    // this frame's ambient actors (drawn again, never culled): up to 16 small ones, the Helmaroc King,
    // then the nearest characters and animals (kMaxPeople), then the item Link is given (1.1.3)
    const void* actors[25];
    int kinds[25];                      // ambientKind's, -1 for Link (the test), 5 the Helmaroc King,
                                        // 6 a character or an animal (ambientPerson), 7 a forest firefly,
                                        // 8 the Great Fairy, 9 Valoo (ambientGiant), 10 the item Link is
                                        // given (Demo_Item)
    float pos[25][3];                   // where they are (the world)
    unsigned nPeople = 0;               // the characters and animals near Link (the log's)
    // anchored in the room: the world to the room (stage space) and the head's, for the painter's
    // placing of each kind
    bool placed = false;
    M4 stageWorld, headStage, worldView;  // worldView: the game camera's view space to the world
    float headY = 0.0f, tableY = 0.0f, headPos[3] = {0, 0, 0};
    float headFwd[3] = {0, 0, -1};  // the head's heading on the ground (LOCAL space)
    // the Helmaroc King's place in the room, taken in front of the head when it first shows
    bool kingPlaced = false;
    float kingAt[3] = {0, 0, 0};
    // the Great Fairy's or Valoo's (1.1.2), the same way: in front of the head when it first shows
    bool giantPlaced = false;
    float giantAt[3] = {0, 0, 0};
    // the item Link is given (1.1.3), the same way: in front of the head when it first shows
    bool itemPlaced = false;
    float itemAt[3] = {0, 0, 0};
    float windYaw = 0.0f, k = 0.0f;
    // the game camera's heading this frame (1.0.8: the particles, the characters and the Helmaroc King
    // turned with it) and the hand's move, turn and size (ambient_move) about the anchor
    float camYaw = 0.0f;
    M4 moved;
    // the wind lines' middle (their emitters'), smoothed
    bool windMidValid = false;
    float windMid[3] = {0, 0, 0};
    uint64_t windMidNs = 0;
    float screenMid[3] = {0, 0, 0};
    float floorY = 0.0f;  // the room's floor (the runtime's, else 1.3 m below the eyes)
    uint64_t placeLogNs = 0;
    int nActors = 0;
    bool testLink = false;
    // anchored in the room (ambient_anchor = world): the world's heading kept from when it started and a
    // pivot following Link smoothly
    bool worldValid = false;
    float worldYaw = 0.0f;
    float pivot[3] = {0, 0, 0};
    uint64_t pivotNs = 0;
    float bestDist = 0.0f;
    cXyz link;
    // the log's: the painter's calls since it last wrote, the ones that drew, and why the others did not
    unsigned paints = 0, drawn = 0, stale = 0, noView = 0;
};
Ambient sAmbient;

// 0..4 for an ambient actor's kind, 7 for the forest firefly (1.1.2), -1 for any other.
// The Forest Firefly (NH, d_a_nh: Forest Haven, the Forbidden Woods) draws its J3D model alone
// (mDoExt_modelUpdateDL, its brk's glow in the material) and no depth read, unlike FF (GXPeekZ): its
// halo is an alpha model (dComIfGd_setAlphaModel), the game's screen glow, not redrawn in the room
int ambientKind(s16 name) {
    switch (name) {
    case fpcNm_KAMOME_e: return 0;
    case fpcNm_DEMO_KMM_e: return 1;
    case fpcNm_KN_e: return 2;
    case fpcNm_KT_e: return 3;
    case fpcNm_FF_e: return 4;
    case fpcNm_NH_e: return 7;
    default: return -1;
    }
}

int collectAmbient(void* actor, void*) {
    const fopAc_ac_c* ac = (const fopAc_ac_c*)actor;
    const int kind = ambientKind(fopAcM_GetName((fopAc_ac_c*)ac));
    if (kind < 0) return 1;
    sAmbient.n[kind]++;
    const float dLink = (ac->current.pos - sAmbient.link).abs();
    if (kind != 4 && dLink < 6000.0f && sAmbient.nActors < 16) {
        const int i = sAmbient.nActors++;
        sAmbient.actors[i] = ac;
        sAmbient.kinds[i] = kind;
        sAmbient.pos[i][0] = ac->current.pos.x, sAmbient.pos[i][1] = ac->current.pos.y, sAmbient.pos[i][2] = ac->current.pos.z;
    }
    if (kind == 0) {
        const float d = (ac->current.pos - sAmbient.link).abs();
        if (sAmbient.best == nullptr || d < sAmbient.bestDist) {
            sAmbient.best = ac;
            sAmbient.bestDist = d;
        }
    }
    return 1;
}

// The characters (an NPC_* process, or the NPC group) and the animals among the actors (the pigs) the
// ambience takes too (1.0.7), within kPeopleRange of Link, the kMaxPeople nearest; never an enemy, nor the
// giants (the Great Deku Tree, the street stalls, Jabun since 1.1.2); Princess Zelda too (1.1.2)
constexpr int kMaxPeople = 6;
constexpr float kPeopleRange = 1000.0f;  // game units (10 m, the characters' draw distance's default)
signed char sIsPerson[fpcNm_MAX_NUM_e];  // 0 unknown, 1 no, 2 yes
// The Helmaroc King in one of its demos (1.1.3, shared by the ambience, the special scene and the giant
// screen's 3D): a demo playing on Outset (the sea stage's room 44) or in the Forsaken Fortress (the stage
// names the game's own code tests: MajyuE outside, majroom/Majroom inside, Mjtower the tower, M2tower its
// second visit), never while its fight's actor (BDK) is there; the bird DEMO_DK (made for its demos), or
// DK while the demo moves it (its demo actor: Outset's DK may be there before the bird's own demo)
fopAc_ac_c* helmarocInDemo() {
    if (dComIfGp_demo_get() == nullptr || dComIfGp_demo_mode() == 0) return nullptr;
    const char* stage = dComIfGp_getStartStageName();
    if (stage == nullptr) return nullptr;
    const bool outset = strcmp(stage, "sea") == 0 && dComIfGp_roomControl_getStayNo() == 44;
    const bool fortress = strcmp(stage, "MajyuE") == 0 || strcmp(stage, "majroom") == 0 ||
                          strcmp(stage, "Majroom") == 0 || strcmp(stage, "Mjtower") == 0 || strcmp(stage, "M2tower") == 0;
    if (!outset && !(fortress && fopAcM_SearchByName(fpcNm_BDK_e) == nullptr)) return nullptr;
    if (fopAc_ac_c* bird = fopAcM_SearchByName(fpcNm_DEMO_DK_e)) return bird;
    fopAc_ac_c* bird = fopAcM_SearchByName(fpcNm_DK_e);
    return bird != nullptr && dComIfGp_demo_getActor(bird->demoActorID) != nullptr ? bird : nullptr;
}

bool ambientPerson(fopAc_ac_c* ac) {
    if (fopAcM_GetGroup(ac) == fopAc_ENEMY_e || fopAcM_GetGroup(ac) == fopAc_PLAYER_e) return false;
    const int name = fopAcM_GetName(ac);
    if (name < 0 || name >= fpcNm_MAX_NUM_e) return false;
    if (sIsPerson[name] == 0) {
        const bool giant = name == fpcNm_NPC_DE1_e || name == fpcNm_NPC_ROTEN_e || name == fpcNm_NPC_JB1_e;
        const bool person = fopAcM_GetGroup(ac) == fopAc_NPC_e || strncmp(pc::censusProcName(name), "NPC_", 4) == 0;
        // the pigs (the ENV group) and Princess Zelda (PZ, 1.1.2: not an NPC_ process) by name
        sIsPerson[name] = !giant && (person || name == fpcNm_KB_e || name == fpcNm_PZ_e) ? 2 : 1;
    }
    return sIsPerson[name] == 2;
}
struct PersonPick {
    fopAc_ac_c* ac[kMaxPeople];
    float d[kMaxPeople];
    int n;
    bool noZelda;  // Ganondorf's fight (1.1.2): Princess Zelda left out
};
int collectPeople(void* actor, void* user) {
    fopAc_ac_c* ac = (fopAc_ac_c*)actor;
    PersonPick& pick = *(PersonPick*)user;
    if (!ambientPerson(ac)) return 1;
    if (pick.noZelda && fopAcM_GetName(ac) == fpcNm_PZ_e) return 1;
    const float d = (ac->current.pos - sAmbient.link).abs();
    if (d > kPeopleRange) return 1;
    sAmbient.nPeople++;
    // kept nearest first
    int at = pick.n;
    while (at > 0 && pick.d[at - 1] > d) at--;
    if (at >= kMaxPeople) return 1;
    for (int j = std::min(pick.n, kMaxPeople - 1); j > at; j--) pick.ac[j] = pick.ac[j - 1], pick.d[j] = pick.d[j - 1];
    pick.ac[at] = ac;
    pick.d[at] = d;
    pick.n = std::min(pick.n + 1, kMaxPeople);
    return 1;
}

// The weather's emitters of a user id alive (the normal group), for the log
int ambientEmitters(u16 id) {
    int n = 0;
    if (JPAEmitterManager* mng = dPa_control_c::getEmitterManager())
        for (JSULink<JPABaseEmitter>* l = mng->mEmtrGroup[0].getFirst(); l != nullptr; l = l->getNext())
            n += l->getObject()->getPcUserID() == id ? 1 : 0;
    return n;
}

void ambientOff() {
    sAmbient.worldValid = false;  // its heading taken again when it starts
    sAmbient.windMidValid = false;
    sAmbient.kingPlaced = sAmbient.giantPlaced = sAmbient.itemPlaced = false;  // their places taken again (1.1.2)
    if (sAmbient.wasOn) {
        aurora_xr_set_ambient(false, 0, nullptr, nullptr, 0.0f, nullptr, 0.0f, 0.0f, 0.0f);
        pc::writef(STDERR_FILENO, "[vr] ambient off\n");
        sAmbient.wasOn = false;
    }
    sAmbient.on = false;
    pc_vr_ambient_actor = nullptr;
}

// screen_cam_depth (1.1.9, the giant screen, wq_xr.cpp): the game camera in effect, game units along its
// view (more: closer), eased (screenCameraUpdate). For this frame's view delta and the ambience's.
float sScreenCam = 0.0f;
uint64_t sScreenCamNs = 0;

// The giant screen's frame (pc_vr_view_begin, mode = pantalla): which actor is ambient, and the
// ambience's view delta, frustum and mask for this frame's draws.
// window: the window's frame (its head pose given; the hole is the window's rectangle)
void ambientFrame(view_class* view, const WqXrTable& table, const fopAc_ac_c* player, const WqXrHead* given = nullptr) {
    sAmbient.flowers = table.ambientFlowers;
    WqXrHead head;
    const bool window = given != nullptr;
    if (window) head = *given;
    if (!table.ambient || view == nullptr || player == nullptr || (!window && !wq_xr_head(&head)) || head.tag == 0 ||
        view->mProjMtx[3][3] != 0.0f || view->mProjMtx[0][0] == 0.0f) {
        ambientOff();
        return;
    }
    sAmbient.link = player->current.pos;
    sAmbient.best = nullptr;
    sAmbient.nActors = 0;
    memset(sAmbient.n, 0, sizeof(sAmbient.n));
    fopAcIt_Executor(collectAmbient, nullptr);
    // the test (ambient_test = link): Link alone
    sAmbient.testLink = table.ambientTestLink;
    if (sAmbient.testLink) {
        sAmbient.actors[0] = player;
        sAmbient.kinds[0] = -1;
        sAmbient.pos[0][0] = player->current.pos.x, sAmbient.pos[0][1] = player->current.pos.y;
        sAmbient.pos[0][2] = player->current.pos.z;
        sAmbient.nActors = 1;
    }
    // the Helmaroc King taking Aryll on Outset (a demo in the sea stage's room 44, the d_a_demo_dk or
    // d_a_dk actor): the bird too, in front of the player in the room (ambientPlace), the scene itself
    // as it is. 1.1.2: its demos in the Forsaken Fortress too (the stage names the game's own code
    // tests: MajyuE outside, majroom/Majroom inside, Mjtower the tower, M2tower the tower's second
    // visit), never while its fight's actor (BDK) is there
    // (helmarocInDemo, 1.1.3)
    bool king = false;
    if (!sAmbient.testLink && sAmbient.nActors < 24) {
        const char* stage = dComIfGp_getStartStageName();
        {
            fopAc_ac_c* bird = helmarocInDemo();
            if (bird != nullptr) {
                king = true;
                const int i = sAmbient.nActors++;
                sAmbient.actors[i] = bird;
                sAmbient.kinds[i] = 5;
                sAmbient.pos[i][0] = bird->current.pos.x, sAmbient.pos[i][1] = bird->current.pos.y;
                sAmbient.pos[i][2] = bird->current.pos.z;
                static char sLogged[8] = "";  // once per stage
                if (strncmp(sLogged, stage, sizeof(sLogged)) != 0)
                    pc::writef(STDERR_FILENO, "[vr] ambient: the Helmaroc King in the room (%s)\n", stage);
                strncpy(sLogged, stage, sizeof(sLogged));
            }
        }
    }
    if (!king) sAmbient.kingPlaced = false;  // its place taken again when it shows next
    // the Great Fairy (BIGELF) and Valoo (DR, on Dragon Roost's peak), 1.1.2: small, in front of the
    // player like the Helmaroc King, while near Link (kGiantRange); the nearest of them. Not DR2 (Valoo in
    // Gohma's fight): its draw holds the room's floor and rocks too
    bool giant = false;
    if (!sAmbient.testLink && sAmbient.nActors < 24) {  // after up to 16 small ones (1.1.2: not left out by them)
        fopAc_ac_c* best = nullptr;
        int bestKind = 0;
        float bestD = 0.0f;
        const struct {
            s16 name;
            int kind;
            float range;  // game units from Link
        } kGiants[] = {{fpcNm_BIGELF_e, 8, 3000.0f}, {fpcNm_DR_e, 9, 6000.0f}};
        for (const auto& g : kGiants) {
            fopAc_ac_c* ac = fopAcM_SearchByName(g.name);
            if (ac == nullptr) continue;
            const float d = (ac->current.pos - sAmbient.link).abs();
            if (d > g.range || (best != nullptr && d >= bestD)) continue;
            best = ac, bestKind = g.kind, bestD = d;
        }
        if (best != nullptr) {
            giant = true;
            const int i = sAmbient.nActors++;
            sAmbient.actors[i] = best;
            sAmbient.kinds[i] = bestKind;
            sAmbient.pos[i][0] = best->current.pos.x, sAmbient.pos[i][1] = best->current.pos.y;
            sAmbient.pos[i][2] = best->current.pos.z;
            static int sLogged = 0;
            if (sLogged != bestKind)
                pc::writef(STDERR_FILENO, "[vr] ambient: %s in the room, %.0f units from Link\n",
                           bestKind == 8 ? "the Great Fairy" : "Valoo", bestD);
            sLogged = bestKind;
        }
    }
    if (!giant) sAmbient.giantPlaced = false;
    // the characters and animals near Link, on the room's floor (ambientPlace)
    sAmbient.nPeople = 0;
    if (!sAmbient.testLink) {
        PersonPick pick{};
        // Princess Zelda (PZ) fights beside Link against Ganondorf at the top of his tower: not while
        // Ganondorf's fight actor (GND) is there, so the room keeps the fight on the screen. Puppet
        // Ganon's fights (BGN, BGN2, BGN3) have no PZ near Link
        pick.noZelda = fopAcM_SearchByName(fpcNm_GND_e) != nullptr;
        fopAcIt_Executor(collectPeople, &pick);
        for (int j = 0; j < pick.n && sAmbient.nActors < 24; j++) {
            const int i = sAmbient.nActors++;
            sAmbient.actors[i] = pick.ac[j];
            sAmbient.kinds[i] = 6;
            sAmbient.pos[i][0] = pick.ac[j]->current.pos.x, sAmbient.pos[i][1] = pick.ac[j]->current.pos.y;
            sAmbient.pos[i][2] = pick.ac[j]->current.pos.z;
        }
    }
    // The item Link is given (1.1.3): the get-item demo's actor (Demo_Item, d_a_demo_item: the model he
    // holds up during the fanfare, a J3D model of its own). Link is not in the room, so it shows in front
    // of the player, at the characters' size. What a character holds (the grandmother's clothes, ...) it
    // draws itself with its own model, so it is in the room already with the character
    bool item = false;
    if (!sAmbient.testLink && sAmbient.nActors < 25) {
        if (fopAc_ac_c* given = fopAcM_SearchByName(fpcNm_Demo_Item_e)) {
            item = true;
            const int i = sAmbient.nActors++;
            sAmbient.actors[i] = given;
            sAmbient.kinds[i] = 10;
            sAmbient.pos[i][0] = given->current.pos.x, sAmbient.pos[i][1] = given->current.pos.y;
            sAmbient.pos[i][2] = given->current.pos.z;
            static bool sLogged = false;
            if (!sLogged) pc::writef(STDERR_FILENO, "[vr] ambient: the item Link is given in the room\n");
            sLogged = true;
        }
    }
    if (!item) sAmbient.itemPlaced = false;
    pc_vr_ambient_actor = sAmbient.nActors > 0 ? sAmbient.actors[0] : nullptr;

    // the screen as a window (roomFromWindow's fields), its picture's aspect the game projection's
    const float p00 = view->mProjMtx[0][0], p11 = view->mProjMtx[1][1];
    WqXrTable scr = table;
    if (!window) {
        scr.windowX = table.screenX;
        scr.windowY = table.screenY;
        scr.windowDistance = table.screenDistance;
        scr.windowYaw = table.screenYaw;
        scr.windowWidth = table.screenWidth;
        scr.windowHeight = table.screenWidth * p00 / p11;
        scr.windowLift = 0.0f;  // the window's camera height (window_lift) is not the screen's
    }
    // the point in front of the screen whose view of it is the camera's frustum, and the scale that
    // puts ambient_focus game units on its plane
    scr.windowDepth = 0.5f * scr.windowHeight * p11;
    const float k = scr.windowDepth / std::max(table.ambientFocus, 1.0f);  // metres per game unit
    // moved, turned and sized by hand (ambient_move) about its anchor; the screen's own place stays for
    // its hole in the mask. Anchored in the room (ambient_anchor = world) the anchor and the scale are
    // the room's own, apart from the screen's place and size (moving or sizing the screen leaves them)
    const float kWorldAnchor[3] = {0.0f, -0.2f, -0.6f};  // LOCAL space: ahead of where the player started
    const float kWorldK = 0.009f;                        // metres per game unit (1.0.1's, which looked right)
    M4 moved = identity();
    {
        const float yaw = table.ambientMove[3], sc = table.ambientScale;
        const float c0 = std::cos(yaw) * sc, s0 = std::sin(yaw) * sc;
        const float screenMid[3] = {table.screenX, table.screenY, -table.screenDistance};
        const float* mid = table.ambientWorld ? kWorldAnchor : screenMid;
        moved.m[0][0] = c0, moved.m[0][2] = s0;
        moved.m[1][1] = sc;
        moved.m[2][0] = -s0, moved.m[2][2] = c0;
        for (int i = 0; i < 3; i++) {
            float r = mid[i];
            for (int j = 0; j < 3; j++) r -= moved.m[i][j] * mid[j];
            moved.m[i][3] = r + table.ambientMove[i];
        }
    }
    M4 c;
    if (table.ambientWorld) {
        // the world's own axes, turned once to the camera's heading when it started (then fixed in the
        // room), scaled about Link (smoothed), Link at the room's anchor; then moved by hand
        const float link[3] = {player->current.pos.x, player->current.pos.y, player->current.pos.z};
        const uint64_t nowP = nowNs();
        if (!sAmbient.worldValid) {
            sAmbient.worldYaw = cameraYaw(view->mViewMtx);
            memcpy(sAmbient.pivot, link, sizeof(link));
            sAmbient.worldValid = true;
        } else {
            const float dx = link[0] - sAmbient.pivot[0], dy = link[1] - sAmbient.pivot[1], dz = link[2] - sAmbient.pivot[2];
            const float a = dx * dx + dy * dy + dz * dz > kSnapDistance * kSnapDistance
                                ? 1.0f
                                : blend((nowP - sAmbient.pivotNs) * 1e-9, 0.25f);
            for (int i = 0; i < 3; i++) sAmbient.pivot[i] += (link[i] - sAmbient.pivot[i]) * a;
        }
        sAmbient.pivotNs = nowP;
        float r[3], u[3], b[3];
        axes(sAmbient.worldYaw, r, u, b);
        M4 rw = identity();
        for (int col = 0; col < 3; col++) {
            rw.m[0][col] = r[col] * kWorldK;
            rw.m[1][col] = u[col] * kWorldK;
            rw.m[2][col] = b[col] * kWorldK;
        }
        const float* mid = kWorldAnchor;
        for (int row = 0; row < 3; row++)
            rw.m[row][3] = mid[row] - (rw.m[row][0] * sAmbient.pivot[0] + rw.m[row][1] * sAmbient.pivot[1] +
                                       rw.m[row][2] * sAmbient.pivot[2]);
        c = mul(mul(mul(headFromStage(head), moved), rw), rigidInverse(view->mViewMtx));
        sAmbient.placed = true;
        sAmbient.stageWorld = mul(moved, rw);
        sAmbient.headStage = headFromStage(head);
        sAmbient.worldView = rigidInverse(view->mViewMtx);
        sAmbient.headY = head.pos[1];
        memcpy(sAmbient.headPos, head.pos, sizeof(sAmbient.headPos));
        {
            // the head's forward (-z) on the ground
            const float qx = head.rot[0], qy = head.rot[1], qz = head.rot[2], qw = head.rot[3];
            float fx = -2.0f * (qx * qz + qw * qy), fz = -(1.0f - 2.0f * (qx * qx + qy * qy));
            const float l = std::sqrt(fx * fx + fz * fz);
            if (l > 1e-3f) sAmbient.headFwd[0] = fx / l, sAmbient.headFwd[1] = 0.0f, sAmbient.headFwd[2] = fz / l;
        }
        sAmbient.tableY = scr.windowY - 0.5f * scr.windowHeight;  // the screen's (or the window's) bottom edge
        sAmbient.floorY = head.floorValid ? head.floorY : head.pos[1] - 1.3f;
        // the crabs and small birds gather around the anchor (the field keeps its name)
        memcpy(sAmbient.screenMid, kWorldAnchor, sizeof(kWorldAnchor));
        sAmbient.windYaw = sAmbient.worldYaw;
        sAmbient.camYaw = cameraYaw(view->mViewMtx);
        sAmbient.moved = moved;
        sAmbient.k = kWorldK;
    } else {
        sAmbient.worldValid = false;
        sAmbient.placed = false;
        c = mul(mul(headFromStage(head), moved), roomFromCameraView(scr, k));
        if (!window && sScreenCam != 0.0f) {  // the ambience anchored to the camera follows it
            M4 cam = identity();
            cam.m[2][3] = sScreenCam;
            c = mul(c, cam);
        }
    }
    toMtx(c, sAmbient.delta);
    projParams(view->mProjMtx, sAmbient.projFrom);
    const float gameFar =
        std::fabs(sAmbient.projFrom[4]) > 1e-9f ? std::fabs(sAmbient.projFrom[5] / sAmbient.projFrom[4]) : 0.0f;
    const float far = std::max(kWindowFar, gameFar * k);
    const float fov[4] = {head.tanLeft, head.tanRight, head.tanDown, head.tanUp};
    Mtx44 p;
    C_MTXFrustum(p, kNear * fov[3], kNear * fov[2], kNear * fov[0], kNear * fov[1], kNear, far);
    projParams(p, sAmbient.projTo);
    const float eyeShift = -p[0][0] * head.ipd * 0.5f;
    const M4 screenHead = mul(windowTableFromRoom(scr), stageFromHead(head));
    float sfh[12];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) sfh[i * 4 + j] = screenHead.m[i][j];
    const float half[2] = {0.5f * scr.windowWidth, 0.5f * scr.windowHeight};
    if (!window) wq_xr_set_frame_view(head.tag, false, nullptr);  // the window's frame sets its own
    // the edge's softness; negative: not hidden where the screen is (ambient_mask 0)
    aurora_xr_set_ambient(true, head.tag, sfh, sAmbient.projTo, eyeShift, half, table.ambientRange,
                          0.4f * table.ambientRange, table.ambientMask ? 0.03f : -0.03f);
    sAmbient.on = true;

    const uint64_t now = nowNs();
    if (!sAmbient.wasOn || now - sAmbient.lastLogNs > 5000000000ull) {
        sAmbient.lastLogNs = now;
        pc::writef(STDERR_FILENO,
                   "[vr] ambient: seagulls %u (demo %u), crabs %u, small birds %u, fireflies %u, forest fireflies "
                   "%u, characters and "
                   "animals %u; rain %d; test "
                   "%s %d, %d packets; screen %.2f x %.2f m, eye point %.2f m in front, "
                   "%.4f m per unit, range %.1f m; paints %u (drawn %u, stale %u, no view %u); weather: "
                   "%d seagull and %d wind line emitters, snow %d, spores/ash %d\n",
                   sAmbient.n[0], sAmbient.n[1], sAmbient.n[2], sAmbient.n[3], sAmbient.n[4], sAmbient.n[7],
                   sAmbient.nPeople,
                   g_env_light.mRainCount,
                   table.ambientTestLink ? "Link (test)" : sAmbient.nActors > 0 ? "actors" : "no actors",
                   sAmbient.nActors, sAmbient.recN,
                   scr.windowWidth, scr.windowHeight, scr.windowDepth, k, table.ambientRange, sAmbient.paints,
                   sAmbient.drawn, sAmbient.stale, sAmbient.noView, ambientEmitters(dPa_name::ID_AK_JN_KAMOME00),
                   ambientEmitters(dPa_name::ID_AK_JN_WINDLINE00), g_env_light.mSnowCount, g_env_light.mHousiCount);
        sAmbient.paints = sAmbient.drawn = sAmbient.stale = sAmbient.noView = 0;
    }
    sAmbient.wasOn = true;
}

// The ambient actor's clips: never culled, so what flies out of the camera's frame is still drawn
bool ambientClipActor() {
    return sAmbient.on && pc_vr_ambient_actor != nullptr && pc_vr_clip_actor != nullptr &&
           pc_vr_ambient_is(pc_vr_clip_actor);
}

// The census's window line (COS_CENSUS, pc_census.cpp; logging only): what passes the window's
// culling, by who asked (pc_vr_clip_actor's process name, else pc_vr_clip_kind, else "untagged"), per
// second with the culling's own line; the tests let through by kKeepRadius (beyond the window's draw
// distance but large) and the BG's (the rooms' terrain, d_a_bg / d_a_lod_bg) apart.
struct WinCensus {
    static constexpr int kKinds = 12;
    static constexpr int kSlots = fpcNm_MAX_NUM_e + kKinds + 1;  // the actors, the kinds, untagged
    uint32_t tests[kSlots];
    uint32_t drawn[kSlots];
    const char* kind[kKinds];
    int kinds = 0;
    uint32_t keep = 0, keepDrawn = 0;
};
WinCensus sWin;

int winCensusSlot() {
    if (pc_vr_clip_actor != nullptr) {
        const int name = fopAcM_GetName((void*)pc_vr_clip_actor);
        if (name >= 0 && name < fpcNm_MAX_NUM_e) return name;
    } else if (pc_vr_clip_kind != nullptr) {
        for (int i = 0; i < sWin.kinds; i++)
            if (sWin.kind[i] == pc_vr_clip_kind || strcmp(sWin.kind[i], pc_vr_clip_kind) == 0) return fpcNm_MAX_NUM_e + i;
        if (sWin.kinds < WinCensus::kKinds) {
            sWin.kind[sWin.kinds] = pc_vr_clip_kind;
            return fpcNm_MAX_NUM_e + sWin.kinds++;
        }
    }
    return WinCensus::kSlots - 1;
}

const char* winCensusName(int slot) {
    if (slot < fpcNm_MAX_NUM_e) return pc::censusProcName(slot);
    if (slot < WinCensus::kSlots - 1) return sWin.kind[slot - fpcNm_MAX_NUM_e];
    return "untagged";
}

void winCensusLog() {
    char line[1024];
    size_t len = 0;
    auto put = [&](const char* fmt, auto... a) {
        if (len >= sizeof(line) - 1) return;
        const int n = snprintf(line + len, sizeof(line) - len, fmt, a...);
        if (n > 0) len = std::min(len + (size_t)n, sizeof(line) - 1);
    };
    uint32_t tests = 0, drawn = 0;
    for (int i = 0; i < WinCensus::kSlots; i++) tests += sWin.tests[i], drawn += sWin.drawn[i];
    put("[census] window: %u tests, %u drawn; kKeepRadius kept %u (%u drawn); BG %u/%u, LOD_BG %u/%u; drawn by kind",
        tests, drawn, sWin.keep, sWin.keepDrawn, sWin.drawn[fpcNm_BG_e], sWin.tests[fpcNm_BG_e],
        sWin.drawn[fpcNm_LODBG_e], sWin.tests[fpcNm_LODBG_e]);
    // the top 15 by drawn (each as drawn/tests), picked by clearing what is printed
    for (int printed = 0; printed < 15; printed++) {
        int best = -1;
        for (int i = 0; i < WinCensus::kSlots; i++)
            if (sWin.drawn[i] != 0 && (best < 0 || sWin.drawn[i] > sWin.drawn[best])) best = i;
        if (best < 0) break;
        put("%s %sx%u/%u", printed == 0 ? "" : ",", winCensusName(best), sWin.drawn[best], sWin.tests[best]);
        sWin.drawn[best] = 0;
    }
    pc::writef(STDERR_FILENO, "%s\n", line);
    memset(sWin.tests, 0, sizeof(sWin.tests));
    memset(sWin.drawn, 0, sizeof(sWin.drawn));
    sWin.keep = sWin.keepDrawn = 0;
}

// A sphere (view space, game units) against the table's box (or what the window shows): 1 culled, 0
// drawn. The margin keeps
// what the rig is about to bring onto the table; nothing above the table is cut, nor a bird about the
// room.
int cullSphereView(const float p[3], float radius) {
    float t[3];
    xform(s.tableFromView, p, t);
    const float r = radius * s.k;
    if (s.window) {
        // the window: what it shows, from the head (and coming out of it), as far as the game itself
        // draws it (its clipper's far, which actors' culling sets to their own draw distances and the
        // camera's frustum test would have applied) and the window's draw distance (the horizon:
        // window_draw_distance), which keeps the large models (the sea, the islands' low detail)
        s.cullTests++;
        const float depth = -p[2] - radius;  // game units in front of the game camera
        const float kKeepRadius = 5000.0f;   // 50 m: the sea's and the islands' models
        // the room's ambience: its actors (the free spheres) drawn wherever they are
        for (int i = 0; i < sBirds.n; i++) {
            const float* b = sBirds.t[i];
            const float dx = t[0] - b[0], dy = t[1] - b[1], dz = t[2] - b[2];
            if (std::sqrt(dx * dx + dy * dy + dz * dz) < b[3] + r / std::min(s.winHalfW, s.winHalfH)) return 0;
        }
        const bool far = depth > mDoLib_clipper::mClipper.getFar() || (depth > s.winDrawUnits && radius < kKeepRadius);
        const int out = far ? 1 : cullWindow(t, r);
        if (out) s.cullHidden++;
        if (far) s.cullFarHidden++;
        const bool census = pc::censusOn();
        if (census) {
            const int slot = winCensusSlot();
            sWin.tests[slot]++;
            if (!out) sWin.drawn[slot]++;
            if (!far && depth > s.winDrawUnits) {
                sWin.keep++;
                if (!out) sWin.keepDrawn++;
            }
        }
        const uint64_t now = nowNs();
        if (now - s.cullLogNs > 1000000000ull) {
            if (census && s.cullLogNs != 0) winCensusLog();
            if (s.cullLogNs != 0)
                pc::writef(STDERR_FILENO,
                           "[vr] culling by the window: %lu tests, %lu culled in the last second (%lu by distance, "
                           "beyond %.0f m)\n",
                           s.cullTests, s.cullHidden, s.cullFarHidden, s.winDrawUnits / kUnitsPerMetre);
            s.cullTests = s.cullHidden = s.cullFarHidden = 0;
            s.cullLogNs = now;
        }
        return out;
    }
    for (int i = 0; i < sBirds.n; i++) {
        const float* b = sBirds.t[i];
        const float dx = t[0] - b[0], dy = t[1] - b[1], dz = t[2] - b[2];
        if (std::sqrt(dx * dx + dy * dy + dz * dz) < b[3] + r / s.halfX) return 0;
    }
    const float margin = 0.15f;
    s.cullTests++;
    const bool out = s.sphere ? std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]) - r / s.halfX > 1.0f + margin
                              : std::fabs(t[0]) - r / s.halfX > 1.0f + margin ||
                                    std::fabs(t[2]) - r / s.halfZ > 1.0f + margin || t[1] + r / s.below < -1.0f - margin;
    if (out) s.cullHidden++;
    const uint64_t now = nowNs();
    if (now - s.cullLogNs > 1000000000ull) {
        if (s.cullLogNs != 0)
            pc::writef(STDERR_FILENO, "[vr] culling by the table: %lu tests, %lu culled in the last second\n",
                       s.cullTests, s.cullHidden);
        s.cullTests = s.cullHidden = 0;
        s.cullLogNs = now;
    }
    return out ? 1 : 0;
}

// The window's frustum fitted to what it can show (its rectangle, and the half cylinder the pop-out comes
// out into, every 30 degrees), seen from both eyes, as tangents from the
// head's axes (left and down < 0) with a margin for the head moving before the frame is shown, within
// the head's own (which has its margin already). False (the head's frustum) when a corner is at or
// behind the eyes' plane, or the window is out of view. The same pixels then cover only the window:
// more of them per degree.
bool fitWindowFrustum(const WqXrTable& table, const WqXrHead& head, float popout, float out[4]) {
    const M4 headWindow = mul(headFromStage(head), roomFromWindow(table));
    const float hw = 0.5f * table.windowWidth, hh = 0.5f * table.windowHeight;
    float corners[14][3];
    int n = 0;
    for (int sy = -1; sy <= 1; sy += 2)
        for (int sx = -1; sx <= 1; sx += 2) {
            const float c[3] = {sx * hw, sy * hh, 0.0f};
            xform(headWindow, c, corners[n++]);
        }
    if (popout > 0.0f) {
        for (int sy = -1; sy <= 1; sy += 2)
            for (int step = 1; step <= 5; step++) {
                const float angle = float(step) * 0.5235988f;
                const float c[3] = {hw * std::cos(angle), sy * hh, popout * std::sin(angle)};
                xform(headWindow, c, corners[n++]);
            }
    }
    float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
    for (int i = 0; i < n; i++) {
        const float z = -corners[i][2];
        if (z < 0.05f) return false;
        for (int eye = -1; eye <= 1; eye += 2) {
            const float tx = (corners[i][0] - eye * 0.5f * head.ipd) / z, ty = corners[i][1] / z;
            lo[0] = std::min(lo[0], tx), hi[0] = std::max(hi[0], tx);
            lo[1] = std::min(lo[1], ty), hi[1] = std::max(hi[1], ty);
        }
    }
    // the margin: 8% of the span on each side and 0.03 (about 2 degrees)
    for (int a = 0; a < 2; a++) {
        const float m = 0.08f * (hi[a] - lo[a]) + 0.03f;
        lo[a] -= m, hi[a] += m;
    }
    // out is left as it was (the head's) when the fit fails: the window out of the head's frustum
    const float f[4] = {std::max(lo[0], head.tanLeft), std::min(hi[0], head.tanRight), std::max(lo[1], head.tanDown),
                        std::min(hi[1], head.tanUp)};
    if (f[1] - f[0] <= 0.02f || f[3] - f[2] <= 0.02f) return false;
    memcpy(out, f, sizeof f);
    return true;
}

// See Link through what stands in front of him (seethrough_radius, Aurora patch 0031): with the view
// delta, Link's middle in the head's space (headFromWorld: the head from the game's world) and a cone
// from the eyes' midpoint toward him, radius game metres wide at him. The world's fragments within it
// and nearer than him by more than a margin (his own size: his draws, his shield, the ground at his
// feet stay) are discarded, dithered over a soft edge: the trees, the grass and the walls between the
// eyes and Link are cut away, and Link and what is behind him show. The same volume for both eyes.
const float kLinkMiddle = 60.0f;      // game units above his feet
const float kSeeMargin = 100.0f;      // game units before him: what is nearer is cut
const float kSeeSoftDepth = 40.0f;    // game units: the cut fades in over this toward him
const float kSeeSoftEdge = 0.35f;     // of the radius, dithered at the cone's edge

// This frame's see-through and clip plane (the window's), put back after the ambience's draws
f32 sSeeParams[8], sClipPlane[4];
bool sSeeOn = false, sClipOn = false;
// the window's pop-out volume (Aurora patch 0037, 1.1.5): its table from the head and the camera's depth
f32 sPopClip[12], sPopDepth = 0.0f;
bool sPopClipOn = false;

void seeThrough(const M4& headFromWorld, const fopAc_ac_c* player, float radiusMetres, float k) {
    if (radiusMetres <= 0.0f || player == nullptr) return;  // off: Aurora turns it off every frame
    const float p[3] = {player->current.pos.x, player->current.pos.y + kLinkMiddle, player->current.pos.z};
    float l[3];
    xform(headFromWorld, p, l);
    const float dist = std::sqrt(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
    if (dist < 1e-3f) return;
    const float r = radiusMetres * kUnitsPerMetre * k;  // metres in the head's space
    const f32 params[8] = {l[0], l[1], l[2], kSeeSoftDepth * k, r / dist, kSeeMargin * k, kSeeSoftEdge, 0.0f};
    AuroraSetSeeThrough(params);
    memcpy(sSeeParams, params, sizeof(sSeeParams));
    sSeeOn = true;
}

// The window's frame (mode = ventana), from pc_vr_view_begin: the view delta from the game camera's view
// to the head's through the window, the head's frustum (both eyes, as the diorama's: the frustum is the
// head's, wider than the window, and the eyes' mask cuts it to what each eye sees through the window),
// the eyes' mask as the window (Aurora patch 0030) and the culling against what it shows.
bool windowBegin(view_class* view, const WqXrTable& table, const WqXrHead& head, const fopAc_ac_c* player) {
    s.window = true;
    s.immersive = table.immersive;
    if (s.immersive) {
        const float* q = head.rot;
        s.immFwd[0] = -2.0f * (q[0] * q[2] + q[3] * q[1]);
        s.immFwd[1] = -2.0f * (q[1] * q[2] - q[3] * q[0]);
        s.immFwd[2] = -(1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1]));
    }
    s.k = 1.0f / (table.windowScale * kUnitsPerMetre);  // metres per game unit
    s.winHalfW = 0.5f * table.windowWidth;
    s.winHalfH = 0.5f * table.windowHeight;
    s.winDepth = table.windowDepth;
    s.winPopout = table.windowPopout;
    // the draw distance: the same metres of the room whatever the scale (the game's metres times it)
    s.winDrawUnits = table.windowDrawDistance * table.windowScale * kUnitsPerMetre;
    const M4 roomView = roomFromCameraView(table, s.k);
    const M4 tableRoom = windowTableFromRoom(table);
    {
        // the world from the room: roomView (a turn, a move and the scale s.k) undone, then the camera's view
        // (2.5: the window's too, the hand's laser through it)
        const float k2 = s.k * s.k;
        M4 viewFromRoom = identity();
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) viewFromRoom.m[r][c] = roomView.m[c][r] / k2;
            viewFromRoom.m[r][3] = 0.0f;
            for (int c = 0; c < 3; c++) viewFromRoom.m[r][3] -= viewFromRoom.m[r][c] * roomView.m[c][3];
        }
        s.worldFromRoom = mul(rigidInverse(view->mViewMtx), viewFromRoom);
        s.worldFromRoomValid = true;
    }
    // the culling's table from the world (cullSetup takes the current camera's view off again)
    s.tableFromWorld = mul(mul(tableRoom, roomView), fromMtx(view->mViewMtx));
    s.tableValid = true;
    s.cullViewValid = false;
    {
        float t[3];
        xform(tableRoom, head.pos, t);
        s.winHead[0] = t[0] * s.winHalfW;
        s.winHead[1] = t[1] * s.winHalfH;
        s.winHead[2] = t[2];
    }

    // C = V_head * WindowPose * T(0, 0, +depth) * S(k)
    const M4 c = mul(headFromStage(head), roomView);
    toMtx(c, s.delta);
    // the far plane: the game's own (its projection: P23 / P22 = far) at the window's scale, at least
    // kWindowFar. Not brought in to the draw distance: with the reversed float depth it costs nothing
    // where it is, and nearer it would cut the sky's dome and the sea's far edge with a hard line; the
    // game's fog already hazes the horizon
    projParams(view->mProjMtx, s.projFrom);
    const float gameFar = std::fabs(s.projFrom[4]) > 1e-9f ? std::fabs(s.projFrom[5] / s.projFrom[4]) : 0.0f;
    const float far = std::max(kWindowFar, gameFar * s.k);
    // the frustum fitted to the window (the XR layer submits the eyes with the same tangents, given
    // with the frame's tag: wq_xr_set_frame_view), else the head's
    const float popout = std::max(0.0f, std::min(table.windowPopout, table.windowDepth - kWindowCameraGap));
    float fov[4] = {head.tanLeft, head.tanRight, head.tanDown, head.tanUp};
    const bool fitted = !table.immersive && fitWindowFrustum(table, head, popout, fov);
    wq_xr_set_frame_view(head.tag, true, fitted ? fov : nullptr);
    Mtx44 p;
    C_MTXFrustum(p, kNear * fov[3], kNear * fov[2], kNear * fov[0], kNear * fov[1], kNear, far);
    projParams(p, s.projTo);
    const float eyeShift = -p[0][0] * head.ipd * 0.5f;
    aurora_xr_set_eye_shift(true, 0.0f, eyeShift);
    float tfh[12];
    {
        const M4 tableHead = mul(tableRoom, stageFromHead(head));
        float tfhIn[12];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++) tfhIn[i * 4 + j] = tableHead.m[i][j];
        // the picture ends sharp at the window's rectangle, under its frame (1.0.8: no fade at its sides,
        // the shader's least, 1e-3 of the half width); what comes out is opaque up to a thin edge
        // (window_fade) at the pop-out's front; with the pop-out off (window_popout_on 0) nothing in
        // front of the window's plane is shown
        float fade[4] = {1e-3f, 1e-3f, std::max(table.windowFade, 0.005f), table.immersive ? 4.0f : 2.0f};
        memcpy(tfh, tfhIn, sizeof(tfh));
        aurora_xr_set_diorama_mask(tfhIn, s.projTo, eyeShift, fade);
        aurora_xr_set_diorama_window(popout, table.windowDepth);
    }
    // the birds fly in the world behind the window, at its size; with the room's ambience (ambient) the
    // game's ambient actors near the window are kept outside its frame too, fading away from it
    sBirds.n = 0;
    if (table.ambient && table.window && !table.immersive) {  // not in a special scene through the window
        ambientFrame(view, table, player, &head);  // as the screen's, the window its hole
    } else {
        ambientOff();
    }
    aurora_xr_set_diorama_free(sBirds.n > 0 ? &sBirds.t[0][0] : nullptr, sBirds.n);
    aurora_xr_set_frame_info(head.tag, true);
    AuroraSetViewDelta(&s.delta[0][0], s.projFrom, s.projTo);
    seeThrough(mul(c, fromMtx(view->mViewMtx)), player, table.seeThroughRadius, s.k);
    if (!table.immersive) {
        // what the game camera sees in front of the pop-out's front (the window's plane with the pop-out
        // off) is not drawn at all (Aurora patch 0031's clip plane), so what is behind it shows, rather
        // than the mask fading it into a see-through hole: the window's +z (toward the player) in the
        // head's space, through the point popout in front of its middle
        const M4 headWindow = mul(headFromStage(head), roomFromWindow(table));
        const float n[3] = {headWindow.m[0][2], headWindow.m[1][2], headWindow.m[2][2]};
        const float o[3] = {0.0f, 0.0f, popout};
        float at[3];
        xform(headWindow, o, at);
        const f32 plane[4] = {n[0], n[1], n[2], -(n[0] * at[0] + n[1] * at[1] + n[2] * at[2])};
        AuroraSetClipPlane(plane);
        memcpy(sClipPlane, plane, sizeof(sClipPlane));
        sClipOn = true;
        // ... and its sides (Aurora patches 0037, 0040): what is in front of the window's plane outside the
        // half cylinder on it (where the mask cuts it) is not drawn either, so the game behind it shows
        // there, not the room in its shape (the branches beside the window)
        if (popout > 0.0f) {
            memcpy(sPopClip, tfh, sizeof(sPopClip));
            sPopDepth = popout;
            AuroraSetPopoutClip(sPopClip, sPopDepth);
            sPopClipOn = true;
        }
    }
    // the sky's things built around the camera's eye: drawn as they are, beyond the window
    memcpy(s.skyDelta, s.delta, sizeof(s.skyDelta));
    s.on = true;
    s.skyOn = false;

    const uint64_t now = nowNs();
    if (!s.wasOn || now - s.lastLogNs > 5000000000ull) {
        pc::writef(STDERR_FILENO,
                   "[vr] window: %.2f x %.2f m at (%.2f, %.2f, %.2f), %.0f deg; %.4f m per unit (scale %.2f), camera "
                   "%.2f m in front, coming out %.2f m, far %.0f m; frustum %s (%.2f %.2f %.2f %.2f); head (%.2f, %.2f, %.2f), %.2f m from the window, tag %u, "
                   "ipd %.3f\n",
                   table.windowWidth, table.windowHeight, table.windowX, table.windowY, -table.windowDistance,
                   table.windowYaw * 57.2958f, s.k, table.windowScale, table.windowDepth, table.windowPopout, far,
                   fitted ? "fitted to the window" : "the head's", fov[0], fov[1], fov[2], fov[3],
                   head.pos[0], head.pos[1], head.pos[2], s.winHead[2], head.tag, head.ipd);
        s.lastLogNs = now;
    }
    s.wasOn = true;
    return true;
}

// A demo starting: which one (the stage, the room, the running event's name), for the special scenes
// to come.
// The giant screen's 3D in cutscenes and dialogues (1.1.3, wq_xr_set_scene_3d): the view depth (game units)
// of the nearest character the camera sees, Link, the characters and animals the ambience takes, the
// enemies, minus a margin for their size (kSceneMargin): the screen's focus goes no farther, so nothing
// comes out of the screen. The camera's own target too (what it looks at).
constexpr float kSceneMargin = 60.0f;
struct SceneNear {
    const view_class* view;
    float near;
};
int collectSceneNear(void* actor, void* user) {
    fopAc_ac_c* ac = (fopAc_ac_c*)actor;
    SceneNear& sn = *(SceneNear*)user;
    const int group = fopAcM_GetGroup(ac);
    if (group != fopAc_PLAYER_e && group != fopAc_ENEMY_e && !ambientPerson(ac)) return 1;
    // only what the game drew (1.1.4): fopAc_Draw marks the actors it did not draw (culled, hidden, too
    // far) with the condition NODRAW
    if (fopAcM_CheckCondition(ac, fopAcCnd_NODRAW_e) != 0) return 1;
    const Mtx& v = sn.view->mViewMtx;
    // about its middle: 50 units above its feet (the world's up, 1.1.4)
    const cXyz p(ac->current.pos.x, ac->current.pos.y + 50.0f, ac->current.pos.z);
    const float vx = v[0][0] * p.x + v[0][1] * p.y + v[0][2] * p.z + v[0][3];
    const float vy = v[1][0] * p.x + v[1][1] * p.y + v[1][2] * p.z + v[1][3];
    const float d = -(v[2][0] * p.x + v[2][1] * p.y + v[2][2] * p.z + v[2][3]);
    if (d <= 1.0f) return 1;
    // in the camera's frame (a little beyond its edges: what crosses them counts)
    const float px = sn.view->mProjMtx[0][0], py = sn.view->mProjMtx[1][1];
    if (std::fabs(px * vx / d) > 1.2f || std::fabs(py * vy / d) > 1.2f) return 1;
    // (1.1.4: one nearer than the margin counts too, the nearest of all; it was left out)
    const float n = std::max(d - kSceneMargin, 1.0f);
    if (sn.near == 0.0f || n < sn.near) sn.near = n;
    return 1;
}
float sceneNearest(const view_class* view) {
    SceneNear sn{view, 0.0f};
    fopAcIt_Executor(collectSceneNear, &sn);
    const float lx = view->mLookat.mCenter.x - view->mLookat.mEye.x, ly = view->mLookat.mCenter.y - view->mLookat.mEye.y,
                lz = view->mLookat.mCenter.z - view->mLookat.mEye.z;
    const float dist = std::sqrt(lx * lx + ly * ly + lz * lz);
    const float target = std::max(dist - kSceneMargin, 1.0f);
    if (dist > 1.0f && (sn.near == 0.0f || target < sn.near)) sn.near = target;
    return sn.near;
}

void logDemoStart() {
    dEvt_control_c* evt = g_dComIfG_gameInfo.play.getEvent();
    dEvent_manager_c& mng = g_dComIfG_gameInfo.play.getEvtManager();
    const s16 id = evt != nullptr ? evt->mEventId : -1;
    dEvDtEvent_c* data = id >= 0 ? mng.getEventData(id) : nullptr;
    char name[sizeof(data->mName) + 1] = "?";
    if (data != nullptr) {
        memcpy(name, data->mName, sizeof(data->mName));
        name[sizeof(data->mName)] = '\0';
    }
    const char* stage = dComIfGp_getStartStageName();
    pc::writef(STDERR_FILENO, "[vr] demo start: stage %s, room %d, event %d \"%s\", Helmaroc King %s\n",
               stage != nullptr ? stage : "?", dComIfGp_roomControl_getStayNo(), (int)id, name,
               fopAcM_SearchByName(fpcNm_DK_e) != nullptr || fopAcM_SearchByName(fpcNm_DEMO_DK_e) != nullptr ? "here"
                                                                                                          : "not here");
}

} // namespace

// The giant screen's game camera (screen_cam_depth): moved along its view as the window's is (the view
// delta; the game's own culling stays the real camera's). Only while the player plays: no move in the game's
// cutscenes, dialogues and first-person views, which frame things close up; closer, it stops short of Link.
static void screenCameraUpdate(const view_class* view, const WqXrTable& table, const fopAc_ac_c* player, bool allowed) {
    constexpr float kLinkGap = 150.0f;  // game units left between the camera and Link
    float want = 0.0f;
    if (allowed && view != nullptr && player != nullptr && view->mProjMtx[3][3] == 0.0f &&
        !dComIfGp_event_runCheck() && dComIfGp_getMesgStatus() == 0) {
        want = table.screenCamDepth * kUnitsPerMetre;
        if (want > 0.0f) {
            const Vec& p = player->current.pos;
            const auto& v = view->mViewMtx;
            const float away = -(v[2][0] * p.x + v[2][1] * p.y + v[2][2] * p.z + v[2][3]);
            want = std::min(want, std::max(0.0f, away - kLinkGap));
        }
    }
    const uint64_t now = nowNs();
    const double dt = sScreenCamNs != 0 ? (now - sScreenCamNs) * 1e-9 : 1.0;
    sScreenCamNs = now;
    sScreenCam += (want - sScreenCam) * blend(dt, 0.1f);
    if (want == 0.0f && std::fabs(sScreenCam) < 0.5f) sScreenCam = 0.0f;
}

// True when the camera moved: this paint's view delta on (the world's; the sky's things stay around the eye)
static bool screenCameraBegin(view_class* view) {
    if (view == nullptr || sScreenCam == 0.0f) return false;
    M4 d = identity();
    d.m[2][3] = sScreenCam;
    toMtx(d, s.delta);
    toMtx(identity(), s.skyDelta);
    projParams(view->mProjMtx, s.projFrom);
    memcpy(s.projTo, s.projFrom, sizeof(s.projTo));
    AuroraSetViewDelta(&s.delta[0][0], s.projFrom, s.projTo);
    s.on = true;
    s.skyOn = false;
    return true;
}

// The open roof's sky (roof_open, wq_sky.cpp): the game's colours and weather while outdoors, nothing new elsewhere.
void roofWeather() {
    stage_stag_info_class* stag = dComIfGp_getStageStagInfo();
    const u32 type = stag != nullptr ? dStage_stagInfo_GetSTType(stag) : u32(dStageType_MISC_e);
    if (type != dStageType_OUTDOORS_e && type != dStageType_SEA_e) {
        wq_xr_set_weather(nullptr, -1.0f, 0.0f, 0.0f);
        return;
    }
    const dScnKy_env_light_c& e = dKy_getEnvlight();
    const GXColorS10* from[4] = {&e.mVrSkyColor, &e.mVrKasumiMaeColor, &e.mVrkumoColor, &e.mVrUsoUmiColor};
    float colors[12];
    int total = 0;
    for (int i = 0; i < 4; i++) {
        colors[i * 3 + 0] = from[i]->r, colors[i * 3 + 1] = from[i]->g, colors[i * 3 + 2] = from[i]->b;
        total += from[i]->r + from[i]->g + from[i]->b;
    }
    float storm = std::min(float(e.mRainCount) / 200.0f, 1.0f);
    if (e.mThunderEff.mMode != 0) storm = 1.0f;
    {
        GXColor amb, dif;
        dKy_get_seacolor(&amb, &dif);
        const float d3[3] = {(float)dif.r, (float)dif.g, (float)dif.b};
        wq_xr_set_sea_color(d3);
    }
    // a stage without a sky of its own has them all black: keep the last ones
    wq_xr_set_weather(total > 0 ? colors : nullptr, storm, e.mThunderEff.mFlashTimer, e.mCurTime);
}

// 1.6: the eye switch over the giant screen and the window (wq_xr.cpp, the open roof's switch). Its picture is the
// game's own eye switch's (daHys_c, d_a_hys.cpp), from the player's disc: Hys.arc loaded as an actor loads it
// (dComIfG_resLoad) once the game is in a stage, its model's textures that the BTP steps through (frames 0 open
// to 3 closed) decoded from their GX format to RGBA8 here on the CPU and handed to the layer; then the arc is let
// go (the layer keeps its copy). Without the arc, the layer's own generic button.
namespace eyeswitch {

uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

void rgb565(uint16_t c, uint8_t* o) {
    o[0] = uint8_t((c >> 11 & 0x1f) * 255 / 31);
    o[1] = uint8_t((c >> 5 & 0x3f) * 255 / 63);
    o[2] = uint8_t((c & 0x1f) * 255 / 31);
    o[3] = 255;
}

void rgb5a3(uint16_t c, uint8_t* o) {
    if (c & 0x8000) {
        o[0] = uint8_t((c >> 10 & 0x1f) * 255 / 31);
        o[1] = uint8_t((c >> 5 & 0x1f) * 255 / 31);
        o[2] = uint8_t((c & 0x1f) * 255 / 31);
        o[3] = 255;
    } else {
        o[0] = uint8_t((c >> 8 & 0xf) * 17);
        o[1] = uint8_t((c >> 4 & 0xf) * 17);
        o[2] = uint8_t((c & 0xf) * 17);
        o[3] = uint8_t((c >> 12 & 0x7) * 255 / 7);
    }
}

// a palette entry (ResTIMG colorFormat: 0 IA8, 1 RGB565, 2 RGB5A3)
void tlutColor(const uint8_t* pal, int fmt, int count, int i, uint8_t* o) {
    if (i >= count) i = 0;
    const uint16_t c = be16(pal + 2 * i);
    if (fmt == 1)
        rgb565(c, o);
    else if (fmt == 2)
        rgb5a3(c, o);
    else
        o[0] = o[1] = o[2] = uint8_t(c & 0xff), o[3] = uint8_t(c >> 8);
}

// The first level of a GX texture (the disc's layout: tiles, big-endian) as RGBA8, w x h; false for a format
// it does not know. I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4, C8, C14X2 and CMPR.
bool decode(const ResTIMG* t, std::vector<uint8_t>& out, int* w, int* h) {
    const int fmt = t->format, tw = t->width, th = t->height;
    if (tw <= 0 || th <= 0 || tw > 1024 || th > 1024) return false;
    const uint8_t* src = (const uint8_t*)t + uint32_t(t->imageOffset);
    const uint8_t* pal = (const uint8_t*)t + uint32_t(t->paletteOffset);
    const int palFmt = t->colorFormat, palCount = t->numColors;
    int bw, bh, bpb;  // a tile's size and its bytes
    switch (fmt) {
    case 0: bw = 8, bh = 8, bpb = 32; break;      // I4
    case 1: bw = 8, bh = 4, bpb = 32; break;      // I8
    case 2: bw = 8, bh = 4, bpb = 32; break;      // IA4
    case 3: bw = 4, bh = 4, bpb = 32; break;      // IA8
    case 4: bw = 4, bh = 4, bpb = 32; break;      // RGB565
    case 5: bw = 4, bh = 4, bpb = 32; break;      // RGB5A3
    case 6: bw = 4, bh = 4, bpb = 64; break;      // RGBA8
    case 8: bw = 8, bh = 8, bpb = 32; break;      // C4
    case 9: bw = 8, bh = 4, bpb = 32; break;      // C8
    case 10: bw = 4, bh = 4, bpb = 32; break;     // C14X2
    case 14: bw = 8, bh = 8, bpb = 32; break;     // CMPR
    default: return false;
    }
    if ((fmt == 8 || fmt == 9 || fmt == 10) && (t->paletteOffset == 0 || palCount == 0)) return false;
    out.assign(size_t(tw) * th * 4, 0);
    const int tilesX = (tw + bw - 1) / bw, tilesY = (th + bh - 1) / bh;
    for (int ty = 0; ty < tilesY; ty++)
        for (int tx = 0; tx < tilesX; tx++) {
            const uint8_t* b = src + size_t(ty * tilesX + tx) * bpb;
            for (int py = 0; py < bh; py++)
                for (int px = 0; px < bw; px++) {
                    const int x = tx * bw + px, y = ty * bh + py;
                    uint8_t c[4] = {0, 0, 0, 0};
                    const int i = py * bw + px;
                    switch (fmt) {
                    case 0: {
                        const uint8_t v = uint8_t((b[i >> 1] >> ((i & 1) ? 0 : 4) & 0xf) * 17);
                        c[0] = c[1] = c[2] = c[3] = v;
                        break;
                    }
                    case 1: c[0] = c[1] = c[2] = c[3] = b[i]; break;
                    case 2:
                        c[0] = c[1] = c[2] = uint8_t((b[i] & 0xf) * 17);
                        c[3] = uint8_t((b[i] >> 4) * 17);
                        break;
                    case 3: c[0] = c[1] = c[2] = b[2 * i + 1], c[3] = b[2 * i]; break;
                    case 4: rgb565(be16(b + 2 * i), c); break;
                    case 5: rgb5a3(be16(b + 2 * i), c); break;
                    case 6:  // AR pairs, then GB pairs
                        c[3] = b[2 * i], c[0] = b[2 * i + 1], c[1] = b[32 + 2 * i], c[2] = b[32 + 2 * i + 1];
                        break;
                    case 8: tlutColor(pal, palFmt, palCount, b[i >> 1] >> ((i & 1) ? 0 : 4) & 0xf, c); break;
                    case 9: tlutColor(pal, palFmt, palCount, b[i], c); break;
                    case 10: tlutColor(pal, palFmt, palCount, be16(b + 2 * i) & 0x3fff, c); break;
                    case 14: {
                        // four 4x4 DXT1 blocks, big-endian, in Z order
                        const uint8_t* d = b + ((py >> 2) * 2 + (px >> 2)) * 8;
                        const uint16_t c0 = be16(d), c1 = be16(d + 2);
                        uint8_t p[4][4];
                        rgb565(c0, p[0]);
                        rgb565(c1, p[1]);
                        for (int k = 0; k < 3; k++) {
                            if (c0 > c1) {
                                p[2][k] = uint8_t((2 * p[0][k] + p[1][k]) / 3);
                                p[3][k] = uint8_t((p[0][k] + 2 * p[1][k]) / 3);
                            } else {
                                p[2][k] = uint8_t((p[0][k] + p[1][k]) / 2);
                                p[3][k] = 0;
                            }
                        }
                        p[2][3] = 255;
                        p[3][3] = c0 > c1 ? 255 : 0;
                        const int sel = d[4 + (py & 3)] >> (6 - 2 * (px & 3)) & 3;
                        memcpy(c, p[sel], 4);
                        break;
                    }
                    }
                    if (x < tw && y < th) memcpy(&out[(size_t(y) * tw + x) * 4], c, 4);
                }
        }
    *w = tw;
    *h = th;
    return true;
}

request_of_phase_process_class sPhase{};
int sState = 0;  // 0 not asked, 1 loading, 2 handed to the layer, -1 failed (the generic button stays)
int sPresses = -1;

// The game thread, every frame of a stage: loads the arc, then hands the frames to the layer
void load() {
    if (sState == 0) sState = 1;
    if (sState != 1) return;
    const cPhs_State st = dComIfG_resLoad(&sPhase, "Hys");
    if (st == cPhs_ERROR_e) {
        sState = -1;
        pc::writef(STDERR_FILENO, "[vr] eye switch: Hys.arc not loaded, the generic button stays\n");
        return;
    }
    if (st != cPhs_COMPLEATE_e) return;
    sState = -1;
    J3DModelData* model = (J3DModelData*)dComIfG_getObjectRes("Hys", dRes_INDEX_HYS_BDL_HYS_e);
    J3DAnmTexPattern* btp = (J3DAnmTexPattern*)dComIfG_getObjectRes("Hys", dRes_INDEX_HYS_BTP_HYS_e);
    J3DTexture* tex = model != nullptr ? model->getTexture() : nullptr;
    if (tex != nullptr && tex->getNum() > 0) {
        int sent = 0;
        const f32 was = btp != nullptr ? btp->getFrame() : 0.0f;
        for (int f = 0; f < 4; f++) {
            u16 no = 0;
            if (btp != nullptr && btp->getUpdateMaterialNum() > 0) {
                btp->setFrame(f32(f));
                btp->getTexNo(0, &no);
            }
            if (no >= tex->getNum()) no = 0;
            const ResTIMG* t = tex->getResTIMG(no);
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            if (t != nullptr && decode(t, rgba, &w, &h)) {
                // 1.6.1: the eye's texture is a quarter of it, the pupil at its top right corner; the model
                // shows it mirrored on both axes (wrap S and T: mirror). The whole eye, 2w x 2h, its pupil in
                // the middle: each quarter the texture flipped toward that corner.
                if (t->wrapS == GX_MIRROR && t->wrapT == GX_MIRROR) {
                    std::vector<uint8_t> whole(size_t(4) * w * h * 4);
                    for (int y = 0; y < 2 * h; y++)
                        for (int x = 0; x < 2 * w; x++) {
                            const int sx = x < w ? x : 2 * w - 1 - x;
                            const int sy = y < h ? h - 1 - y : y - h;
                            memcpy(&whole[(size_t(y) * 2 * w + x) * 4], &rgba[(size_t(sy) * w + sx) * 4], 4);
                        }
                    rgba.swap(whole);
                    w *= 2;
                    h *= 2;
                }
                wq_xr_set_eye_texture(f, rgba.data(), w, h);
                if (f == 0)
                    pc::writef(STDERR_FILENO, "[vr] eye switch: texture %d, GX format %d, %dx%d (palette %d)\n",
                               (int)no, (int)t->format, w, h, t->indexTexture ? (int)t->colorFormat : -1);
                sent++;
            }
        }
        if (btp != nullptr) btp->setFrame(was);  // (the game's own: its actors set it before each use)
        if (sent == 4) {
            sState = 2;
            pc::writef(STDERR_FILENO, "[vr] eye switch: the game's eye, 4 frames\n");
        } else {
            pc::writef(STDERR_FILENO, "[vr] eye switch: %d of 4 frames decoded, the generic button stays\n", sent);
        }
    }
    dComIfG_resDelete(&sPhase, "Hys");  // the layer has its copy: the arc as before (an actor's while one uses it)
}

// The game thread, every frame: the eye's sounds, as the game's switch and a chest opening (no fanfare)
void sounds() {
    bool opened = false;
    const int presses = wq_xr_eye_presses(&opened);
    if (sPresses < 0 || !mDoAud_zelAudio_c::isInitFlag()) {
        sPresses = presses;
        return;
    }
    if (presses == sPresses) return;
    sPresses = presses;
    mDoAud_seStart(JA_SE_OBJ_ARROW_SW_ON, NULL, 0);
    if (opened) {
        mDoAud_seStart(JA_SE_OBJ_TBOX_OPEN_S1, NULL, 0);
        mDoAud_seStart(JA_SE_OBJ_TBOX_UNLOCK, NULL, 0);
    }
}

}  // namespace eyeswitch

bool pc_vr_view_begin(view_class* view) {
    s.on = false;
    sSeeOn = sClipOn = sPopClipOn = false;
    WqXrTable table;
    wq_xr_table(&table);
    if (table.roofOpen) roofWeather();
    WqXrHead head;
    fopAc_ac_c* player = dComIfGp_getPlayer(0);
    // 1.6: the eye switch over the screen (wq_xr.cpp): its picture once the game is in a stage, and its sounds
    if (player != nullptr) eyeswitch::load();
    eyeswitch::sounds();
    // the game's own first-person views, which the model cannot show: the giant screen meanwhile
    // (auto_screen): the telescope (the item, or the scope of an event), looking around, the picto box,
    // aiming the bow, the hookshot, the boomerang and the grappling hook
    // ... and the cutscenes (a demo playing, cine_screen), with the screen's 3D stronger (wq_xr.cpp)
    // (no demo manager in some scenes, as the title's: none playing)
    const bool cutscene = dComIfGp_demo_get() != nullptr && dComIfGp_demo_mode() != 0;
    wq_xr_set_cinematic(cutscene);
    static bool sDemoWas = false;
    if (cutscene && !sDemoWas) logDemoStart();
    sDemoWas = cutscene;
    // The special scenes (special_scenes): the Helmaroc King taking Aryll on Outset (a demo with the
    // bird, the d_a_dk or d_a_demo_dk actor). In the bubble (mode = maqueta), it closes in on the bird:
    // the pivot on it and the span times special_zoom, in and out over a second (updateFocus). With
    // special_window, through the window in any mode instead: the window's pose and size with a deep
    // camera and a large pop-out at the world's own size, so what comes at the camera comes out at the
    // player. Over cine_screen and auto_screen while it plays; the mode as it was after it.
    // (on Outset alone: the sea stage's room 44; the bird's other demos, in the Forsaken Fortress, stay
    // as they are)
    // (1.1.3: the bird while its demo moves it, helmarocInDemo: Outset's other demos, Aryll's talk on the
    // lookout among them, are not the special scene)
    const char* stageName = dComIfGp_getStartStageName();
    {
        // 1.1.8: every change of stage or room in the log (the stage's creation logs only its own start)
        static char sLogStage[16] = "";
        static int sLogRoom = -99;
        const int room = dComIfGp_roomControl_getStayNo();
        if (stageName != nullptr && room >= 0 && (room != sLogRoom || strncmp(stageName, sLogStage, sizeof(sLogStage) - 1) != 0)) {
            sLogRoom = room;
            strncpy(sLogStage, stageName, sizeof(sLogStage) - 1);
            pc::writef(STDERR_FILENO, "[vr] scene: %s room %d\n", sLogStage, room);
        }
    }
    fopAc_ac_c* bird = nullptr;
    fopAc_ac_c* kingNow = cutscene ? helmarocInDemo() : nullptr;
    if (kingNow != nullptr && table.specialScenes && stageName != nullptr && strcmp(stageName, "sea") == 0)
        bird = kingNow;
    // the giant screen's 3D (1.1.3): in a cutscene or a dialogue everything behind the screen, but the
    // Helmaroc King's demos come out (wq_xr.cpp's updateScreenStereo)
    const bool scene3d = cutscene || dComIfGp_getMesgStatus() != 0;
    wq_xr_set_scene_3d(scene3d, kingNow != nullptr, scene3d && view != nullptr ? sceneNearest(view) : 0.0f);
    // the window's pop-out (window_popout) eased to none meanwhile, so what the camera holds close stays
    // behind the window instead of coming out cut by its edges (half a second; the Helmaroc King's
    // demos keep it)
    static float sPopK = 1.0f;
    static uint64_t sPopNs = 0;
    {
        const uint64_t now = nowNs();
        const float dt = sPopNs != 0 ? std::min(0.1f, (float)((now - sPopNs) * 1e-9)) : 0.0f;
        sPopNs = now;
        const float wantK = scene3d && kingNow == nullptr ? 0.0f : 1.0f;
        sPopK += std::clamp(wantK - sPopK, -dt / 0.5f, dt / 0.5f);
    }
    const bool specialScene = bird != nullptr && (table.specialWindow || table.diorama);
    const bool special = specialScene && table.specialWindow;       // through the window
    const bool specialBubble = specialScene && !table.specialWindow;  // the bubble on the bird
    static int sSpecialWas = 0;
    const int specialNow = special ? 1 : specialBubble ? 2 : 0;
    if (specialNow != sSpecialWas) {
        pc::writef(STDERR_FILENO, "[vr] special%s\n",
                   special ? " scene on: the window, 3D for real"
                   : specialBubble ? ": bubble on the Helmaroc King" : " scene off");
        sSpecialWas = specialNow;
    }
    wq_xr_set_special(special);
    const bool firstPersonView =
        dComIfGp_checkPlayerStatus0(0, daPyStts0_TELESCOPE_LOOK_e | daPyStts0_SUBJECT_e | daPyStts0_BOW_AIM_e |
                                           daPyStts0_HOOKSHOT_AIM_e | daPyStts0_BOOMERANG_AIM_e | daPyStts0_ROPE_AIM_e) != 0 ||
        dComIfGp_checkPlayerStatus1(0, daPyStts1_PICTO_BOX_AIM_e) != 0 || dComIfGp_getScopeType() != 0;
    // the immersive mode stays itself while aiming the bow or the boomerang: the hand's laser aims (1.3.4)
    // 2.5: the hookshot and the grappling hook too, and in the model and the window as well: the mode stays (no giant
    // screen, nor when Z fixes a target), the right hand's laser aims (in the window, through it; its edges turn the
    // camera, wq_xr.cpp). Not in a special scene. The world from the room is this frame's (windowBegin, the model's).
    s.immersiveMode = table.immersive;
    // 2.61: the window too, as the immersive mode and the model: no first-person camera, Link seen from behind turns
    // to where the laser lands (2.5's window kept the game's first-person camera: only his arm was seen, and the shot
    // went along the camera's heading, not to the red dot)
    s.handAimMode = !specialScene && (table.immersive || table.diorama || table.window);
    s.laserAim = (table.immersive || table.window || table.diorama) && !specialScene &&
                 dComIfGp_checkPlayerStatus0(0, daPyStts0_BOW_AIM_e | daPyStts0_BOOMERANG_AIM_e |
                                                    daPyStts0_HOOKSHOT_AIM_e | daPyStts0_ROPE_AIM_e) != 0;
    s.worldFromRoomValid = false;
    wq_xr_set_laser(s.laserAim, s.laserUnits * s.k);
    wq_xr_set_aim_invert(pc_aim_invert_y() != 0);
    const bool firstPerson = table.autoScreen && firstPersonView && !s.laserAim;
    // The title screen (intro_2d, fase 2): while its stage (sea_T, Outset behind the logo) is loaded
    // (pc_npc_distance.cpp's introCinematic), the giant screen, flat, whatever the mode, as cine_screen's
    // cutscenes: the layer drops the 3D meanwhile (wq_xr_set_intro_flat), and no ambience. Nothing is
    // written: the mode and the 3D as they were after it, even if the game ends during it.
    const bool intro2d = table.intro2d && pc::introCinematic(nullptr, nullptr);
    static bool sIntro2dWas = false;
    if (intro2d != sIntro2dWas) {
        pc::writef(STDERR_FILENO, "[vr] the title screen: %s\n",
                   intro2d ? "on the giant screen, flat (intro_2d)" : "over: back to the mode and 3D of xr.ini");
        sIntro2dWas = intro2d;
    }
    wq_xr_set_intro_flat(intro2d);
    // 1.1.8 (cine_only, on by default): a real cutscene (a demo, not a dialogue) shows only the giant screen in
    // 3D, in every mode: no model, window or ambience (but the Helmaroc King's demos, the special scenes
    // and the ambience's king); the mode as it was a second after it ends, so short demos chained one
    // after another do not switch the picture each time.
    // (the Helmaroc King's demos are not cutscenes of this kind, and helmarocInDemo may give null between their
    // phases: the king seen less than a second ago counts as there)
    static uint64_t sCutsceneNs = 0, sKingNs = 0;
    if (kingNow != nullptr) sKingNs = nowNs();
    const bool kingRecent = sKingNs != 0 && nowNs() - sKingNs < 1000000000ull;
    if (cutscene && !kingRecent) sCutsceneNs = nowNs();
    const bool cutsceneHeld = cutscene || (sCutsceneNs != 0 && nowNs() - sCutsceneNs < 1000000000ull);
    const bool cineOnly = table.cineScreen && cutsceneHeld && !kingRecent;
    wq_xr_set_cine_screen(cineOnly && !specialScene);
    const bool ownView = !specialScene && (intro2d || firstPerson || cineOnly);
    const bool modeOn = table.diorama || table.window || special;
    // (the first-person camera: not the bow held with Z, in third person, where the 3D stays as it is)
    wq_xr_set_bow_screen(!s.laserAim && dComIfGp_checkPlayerStatus0(0, daPyStts0_BOW_AIM_e) != 0 &&
                         dComIfGp_checkCameraAttentionStatus(0, dCamAttnStts_00000010_e) != 0 && !specialScene &&
                         (!modeOn || ownView));
    const bool want = modeOn && view != nullptr && player != nullptr && !ownView && wq_xr_head(&head);
    if (!want) {
        if (s.wasOn) {
            pc::writef(STDERR_FILENO, "[vr] %s off (%s)\n", s.window ? "window" : "diorama",
                       !modeOn ? "mode" : view == nullptr ? "no camera" : player == nullptr ? "no Link"
                       : intro2d ? "the title screen: the flat screen"
                       : firstPerson ? "telescope or first person: the screen"
                       : ownView ? "a cutscene: the screen" : "no head pose");
            aurora_xr_set_frame_info(0, false);
            if (ownView || !modeOn) {
                // the screen's own 3D meanwhile (wq_xr.cpp), or after a special scene on the screen
                aurora_xr_set_eye_shift(false, 0.0f, 0.0f);
            }
            s.wasOn = false;
            s.rigValid = false;
        }
        s.window = false;
        s.tableValid = false;
        sBirds.n = 0;
        s.focusAmt = 0.0f;
        s.focusValid = false;
        wq_xr_set_talk(false);
        // the stick as on the screen meanwhile (1.0.9): aiming in first person (the hookshot, the bow...)
        // it keeps the game camera's own axes, not the model's last heading
        wq_xr_set_camera_heading(0.0f, false, dComIfGp_getMesgStatus() != 0);
        screenCameraUpdate(view, table, player, !modeOn && !intro2d && !cineOnly && !firstPersonView);
        if (!modeOn && !intro2d && !cineOnly) {
            ambientFrame(view, table, player);
        } else {
            ambientOff();
        }
        return screenCameraBegin(view);
    }
    sScreenCam = 0.0f;  // the model or the window: their own view delta
    if (!table.window && !special) ambientOff();  // the diorama: none (the window's in windowBegin)
    // the game camera's heading on the model (stage space: the world's heading minus the model's turn),
    // for the left stick relative to the player's view (wq_xr.cpp)
    const bool freeControl = !pc::menuOpen() && dMenu_flag() == 0 && !dComIfGp_event_runCheck();
    const u8 mesg = dComIfGp_getMesgStatus();
    static u8 sMesgWas = 0;
    if (mesg != sMesgWas) {
        // when the dialogues' panel shows (with the "[cos] msg" lines, which message)
        pc::writef(STDERR_FILENO, "[vr] message status %u -> %u%s\n", (unsigned)sMesgWas, (unsigned)mesg,
                   dComIfGp_event_runCheck() ? " (event)" : "");
        sMesgWas = mesg;
    }
    if (table.window || special) {
        // the window: the stick as on the screen (the camera looks through the window)
        wq_xr_set_camera_heading(0.0f, false, mesg != 0);
        s.focusAmt = 0.0f;
        s.focusValid = false;
        wq_xr_set_talk(false);
        if (special) {
            WqXrTable w = table;
            w.windowScale = 1.0f;
            w.immersive = false;
            w.windowDepth = table.windowDepthSpecial;
            w.windowPopout = table.windowPopoutSpecial;
            if (!table.window) w.windowLift = 0.0f;  // the window's camera height only in the window mode
            return windowBegin(view, w, head, player);
        }
        WqXrTable w = table;
        w.windowPopout *= sPopK;
        if (table.immersive) {
            // the game's camera where the player stands, in the world at Link's chosen height (he is 125 units tall)
            w.windowScale = 125.0f / (table.immersiveLink * kUnitsPerMetre);
            w.windowDepth = table.immersiveDepth;
            w.windowLift = table.immersiveLift;
            w.windowX = w.windowY = w.windowDistance = w.windowYaw = 0.0f;
            w.windowPopout = 0.0f;
        }
        return windowBegin(view, w, head, player);
    }
    if (s.window) {
        s.window = false;
        s.rigValid = false;  // from the window to the model: the rig starts again at Link
    }
    updateRig(player->current.pos, view->mViewMtx, table.followYaw);
    wq_xr_set_camera_heading(cameraYaw(view->mViewMtx) - s.yaw - table.yaw, freeControl, mesg != 0);

    // The talk zoom (talk_zoom_on): during a cutscene or while a message is open, the bubble closes in
    // on who talks, the span times talk_zoom: the middle between Link and the one he talks to, or, with
    // nobody, what the camera looks at (a cutscene's camera is the game's: its target), in and out over
    // a second (updateFocus); the game's 2D (the dialogue box) on a panel beside the bubble meanwhile
    // (talk_screen, wq_xr.cpp). The Helmaroc King's scene closes in on the bird instead (special_zoom),
    // the bubble's middle on it (the pivot 0.35 radii below the middle, tableFromStage).
    const bool talk = !specialBubble && table.talkZoom > 0.0f && (cutscene || mesg != 0);
    static bool sTalkWas = false;
    if (talk != sTalkWas) {
        pc::writef(STDERR_FILENO, "[vr] talk zoom %s\n", talk ? "on" : "off");
        sTalkWas = talk;
    }
    wq_xr_set_talk(talk);
    if (specialBubble) {
        const float zoomK = table.width / (table.span * table.specialZoom * kUnitsPerMetre);
        const float lift = table.sphere ? 0.35f * 0.5f * table.width / zoomK : 0.0f;
        const float target[3] = {bird->current.pos.x, bird->current.pos.y - lift, bird->current.pos.z};
        updateFocus(target, table.specialZoom);
    } else if (talk) {
        dEvt_control_c* evt = g_dComIfG_gameInfo.play.getEvent();
        fopAc_ac_c* partner = evt != nullptr ? evt->getPtT() : nullptr;
        float target[3];
        if (partner != nullptr && partner != player) {
            target[0] = 0.5f * (player->current.pos.x + partner->current.pos.x);
            target[1] = 0.5f * (player->current.pos.y + partner->current.pos.y);
            target[2] = 0.5f * (player->current.pos.z + partner->current.pos.z);
        } else {
            target[0] = view->mLookat.mCenter.x;
            target[1] = view->mLookat.mCenter.y;
            target[2] = view->mLookat.mCenter.z;
        }
        updateFocus(target, table.talkZoom);
    } else {
        updateFocus(nullptr, 1.0f);
    }
    {
        const float a = focusEase();
        for (int i = 0; i < 3; i++) s.view[i] = s.pivot[i] + (s.focus[i] - s.pivot[i]) * a;
        table.span *= 1.0f + (s.focusZoom - 1.0f) * a;
    }

    // the table: its half sizes, the cut below its top (a quarter of its smaller side), the scale
    s.sphere = table.sphere;
    s.halfX = 0.5f * table.width;
    s.halfZ = table.sphere ? s.halfX : 0.5f * table.depth;
    s.below = table.sphere ? s.halfX : 0.25f * std::min(table.width, table.depth);
    s.k = table.width / (table.span * kUnitsPerMetre);
    const M4 stage = stageFromWorld(table);
    const M4 tableStage = tableFromStage(table);
    s.tableFromWorld = mul(tableStage, stage);
    {
        // 2.5: the world from the room (the stage: a turn, a move and the scale s.k), for the hand's laser
        const float k2 = s.k * s.k;
        M4 inv = identity();
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) inv.m[r][c] = stage.m[c][r] / k2;
            inv.m[r][3] = 0.0f;
            for (int c = 0; c < 3; c++) inv.m[r][3] -= inv.m[r][c] * stage.m[c][3];
        }
        s.worldFromRoom = inv;
        s.worldFromRoomValid = true;
    }
    s.tableValid = true;
    s.cullViewValid = false;

    // C = V_head * Stage * World * V_game^-1: the game camera's view space to the head's (metres)
    const M4 c = mul(mul(headFromStage(head), stage), rigidInverse(view->mViewMtx));
    toMtx(c, s.delta);
    // the frustum both eyes are drawn with: the head's (no fit for the model)
    wq_xr_set_frame_view(head.tag, false, nullptr);
    Mtx44 p;
    C_MTXFrustum(p, kNear * head.tanUp, kNear * head.tanDown, kNear * head.tanLeft, kNear * head.tanRight, kNear, kFar);
    projParams(view->mProjMtx, s.projFrom);
    projParams(p, s.projTo);
    // each eye: the head moved by half the distance between the eyes along its x (the right eye +x):
    // clip.x shifts by -P00 * ipd / 2 for the right eye, the opposite for the left
    const float eyeShift = -p[0][0] * head.ipd * 0.5f;
    aurora_xr_set_eye_shift(true, 0.0f, eyeShift);
    // the eyes' mask (Aurora patch 0026): table from head, the edges' fade in table units
    {
        const M4 tableHead = mul(tableStage, stageFromHead(head));
        float tfh[12];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++) tfh[i * 4 + j] = tableHead.m[i][j];
        const float r = 0.5f * table.width;
        float fade[4] = {table.fade / s.halfX, table.fade / s.halfZ, table.fade / s.below, 0.0f};
        if (table.sphere) fade[0] = fade[1] = fade[2] = table.fade / r, fade[3] = 1.0f;
        aurora_xr_set_diorama_mask(tfh, s.projTo, eyeShift, fade);
    }
    sBirds.n = 0;
    sBirds.range = table.birdRange;
    if (table.birdsFree) fopAcIt_Executor(collectBird, nullptr);
    aurora_xr_set_diorama_free(&sBirds.t[0][0], sBirds.n);
    aurora_xr_set_frame_info(head.tag, true);
    AuroraSetViewDelta(&s.delta[0][0], s.projFrom, s.projTo);
    seeThrough(mul(headFromStage(head), stage), player, table.seeThroughRadius, s.k);
    // the sky's things built around the camera's eye: squeezed to nothing (C = 0)
    memset(s.skyDelta, 0, sizeof(s.skyDelta));
    s.on = true;
    s.skyOn = false;

    const uint64_t now = nowNs();
    if (!s.wasOn || now - s.lastLogNs > 5000000000ull) {
        const float k = table.width / (table.span * kUnitsPerMetre);
        pc::writef(STDERR_FILENO,
                   "[vr] diorama: Link (%.0f, %.0f, %.0f), pivot (%.0f, %.0f, %.0f), heading %.0f deg, %.4f m per "
                   "unit; head (%.2f, %.2f, %.2f) tag %u, ipd %.3f\n",
                   player->current.pos.x, player->current.pos.y, player->current.pos.z, s.pivot[0], s.pivot[1],
                   s.pivot[2], s.yaw * 57.2958f, k, head.pos[0], head.pos[1], head.pos[2], head.tag, head.ipd);
        s.lastLogNs = now;
    }
    s.wasOn = true;
    return true;
}

void pc_vr_view_end(void) {
    if (s.on) {
        AuroraSetViewDelta(nullptr, nullptr, nullptr);
        s.on = false;
    }
    s.skyOn = false;
}

void pc_vr_sky_begin(void) {
    if (s.on && !s.skyOn) {
        AuroraSetViewDelta(&s.skyDelta[0][0], s.projFrom, s.projTo);
        s.skyOn = true;
    }
}

void pc_vr_sky_end(void) {
    if (s.on && s.skyOn) {
        AuroraSetViewDelta(&s.delta[0][0], s.projFrom, s.projTo);
    }
    s.skyOn = false;
}

void pc_vr_setting(const char* key, const char* value) { wq_xr_set(key, value); }
void pc_vr_reset_position(void) { wq_xr_reset_position(); }
bool pc_vr_paused(void) { return wq_xr_paused(); }
bool pc_vr_value(const char* key, char* out, int size) { return wq_xr_value(key, out, size); }
const char* pc_vr_perf_preset(void) { return wq_xr_perf_preset(); }
int pc_vr_resolution(int* base) { return wq_xr_resolution(base); }
float pc_vr_eye_aspect(float windowAspect) { return wq_xr_eye_aspect(windowAspect); }
// The immersive mode's laser: the hand's ray from the room into the world of the last frame drawn
int pc_vr_laser(float* origin, float* direction) {
    if (!s.laserAim || !s.worldFromRoomValid) return 0;
    float o[3], d[3];
    if (!wq_xr_laser_ray(o, d)) return 0;
    xform(s.worldFromRoom, o, origin);
    float dw[3];
    for (int r = 0; r < 3; r++) {
        dw[r] = 0.0f;
        for (int c = 0; c < 3; c++) dw[r] += s.worldFromRoom.m[r][c] * d[c];
    }
    const float len = std::sqrt(dw[0] * dw[0] + dw[1] * dw[1] + dw[2] * dw[2]);
    if (len < 1e-6f) return 0;
    for (int r = 0; r < 3; r++) direction[r] = dw[r] / len;
    // 2.5: the hand in front of the window (or above the model) is behind the game camera, maybe in a wall there: the
    // line starts where it passes the camera's eye (its plane across the view), never behind its start
    s.laserAdvance = 0.0f;
    if (view_class* view = dComIfGd_getView(); view != nullptr && !s.immersive) {
        const cXyz& e = view->mLookat.mEye;
        const cXyz& c = view->mLookat.mCenter;
        float f[3] = {c.x - e.x, c.y - e.y, c.z - e.z};
        const float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        const float fd = fl > 1e-3f ? (f[0] * direction[0] + f[1] * direction[1] + f[2] * direction[2]) / fl : 0.0f;
        if (s.window && fd > 0.1f) {
            const float t = ((e.x - origin[0]) * f[0] + (e.y - origin[1]) * f[1] + (e.z - origin[2]) * f[2]) / fl / fd;
            if (t > 0.0f) {
                for (int r = 0; r < 3; r++) origin[r] += direction[r] * t;
                s.laserAdvance = t;
            }
        }
    }
    return 1;
}

void pc_vr_laser_hit(float units) { s.laserUnits = units + s.laserAdvance; }

int pc_vr_immersive(void) { return s.immersiveMode ? 1 : 0; }
int pc_vr_hand_aim(void) { return s.handAimMode ? 1 : 0; }
int pc_vr_laser_aim(void) { return s.laserAim ? 1 : 0; }
void pc_vr_gpu_gate(void) { wq_xr_gpu_gate(); }

const char* pc_vr_resolution_key(void) { return wq_xr_resolution_key(); }
void pc_vr_menu_state(bool open, float width, float height, bool hovered) {
    wq_xr_menu_state(open, width, height, hovered);
}

int pc_vr_panel_frame(void) {
    // the panel's game settings: their values for it, and its changes applied (and saved)
    for (const char* const* key = wq_xr_panel_game_keys(); *key != nullptr; key++) {
        const char* v = pc_settings_get(*key);
        wq_xr_panel_game_value(*key, v != nullptr ? v : "");
    }
    char key[64], value[64];
    while (wq_xr_panel_take_change(key, sizeof key, value, sizeof value)) {
        pc_settings_set(key, value);
    }
    return wq_xr_panel_flags();
}

int pc_vr_clip_sphere(const f32 m[3][4], const Vec* center, f32 radius) {
    if (ambientClipActor()) return 0;
    if (!cullSetup()) return -1;
    Vec p;
    MTXMultVec(m, center, &p);
    const float v[3] = {p.x, p.y, p.z};
    return cullSphereView(v, radius);
}

int pc_vr_clip_box(const f32 m[3][4], const Vec* max, const Vec* min) {
    if (ambientClipActor()) return 0;
    if (!cullSetup()) return -1;
    // the box's middle and half diagonal, scaled as the matrix scales (its largest column)
    Vec c = {0.5f * (max->x + min->x), 0.5f * (max->y + min->y), 0.5f * (max->z + min->z)};
    const float dx = max->x - min->x, dy = max->y - min->y, dz = max->z - min->z;
    float scale = 0.0f;
    for (int col = 0; col < 3; col++)
        scale = std::max(scale, std::sqrt(m[0][col] * m[0][col] + m[1][col] * m[1][col] + m[2][col] * m[2][col]));
    Vec p;
    MTXMultVec(m, &c, &p);
    const float v[3] = {p.x, p.y, p.z};
    return cullSphereView(v, 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz) * scale);
}

int pc_vr_clip_model(J3DModel* model) {
    if (ambientClipActor()) {
        // every joint shown: its shapes may be out of the camera's frame and in the room
        J3DModelData* data = model->getModelData();
        for (u16 i = 0; i < data->getJointNum(); i++) {
            for (J3DMaterial* mat = data->getJointNodePointer(i)->getMesh(); mat != nullptr; mat = mat->getNext()) {
                mat->getShape()->show();
            }
        }
        return 0;
    }
    if (!cullSetup()) return -1;
    // as J3DUClipper::clipByBox, each joint's box against the table instead of the camera's view
    int hidden = 0;
    J3DModelData* data = model->getModelData();
    for (u16 i = 0; i < data->getJointNum(); i++) {
        J3DJoint* joint = data->getJointNodePointer(i);
        if (joint->getKind() != 0) continue;
        Mtx mtx;
        MTXConcat(j3dSys.getViewMtx(), model->getAnmMtx(i), mtx);
        const bool out = pc_vr_clip_box(mtx, joint->getMax(), joint->getMin()) == 1;
        for (J3DMaterial* mat = joint->getMesh(); mat != nullptr; mat = mat->getNext()) {
            if (out) {
                mat->getShape()->hide();
                hidden++;
            } else {
                mat->getShape()->show();
            }
        }
    }
    return hidden;
}

int pc_vr_ambient_is(const void* actor) {
    for (int i = 0; i < sAmbient.nActors; i++)
        if (sAmbient.actors[i] == actor) return 1;
    return 0;
}

int pc_vr_ambient_jpa_kept(unsigned short userId) {
    return userId == dPa_name::ID_AK_JN_KAMOME00 || userId == dPa_name::ID_AK_JN_WINDLINE00;
}

void pc_vr_ambient_record(void* matPacket, void* shapePacket) {
    if (sAmbient.recFrame != g_Counter.mCounter0) {
        sAmbient.recFrame = g_Counter.mCounter0;
        sAmbient.recN = 0;
    }
    if (sAmbient.recN < (int)(sizeof(sAmbient.rec) / sizeof(sAmbient.rec[0]))) {
        sAmbient.rec[sAmbient.recN++] = {(J3DMatPacket*)matPacket, (J3DShapePacket*)shapePacket, pc_vr_clip_actor};
    }
}

// After the world's lists and the particles: the ambient actor's packets again, marked for Aurora's
// ambience replays (patch 0034) and taken to the room by the ambience's view delta; then the paint's
// own view delta (60 fps's, or none) again. J3DMatPacket::draw's steps, for this packet's own shape
// (its list may hold another model's shapes merged into it).
// Anchored in the room, each kind its own place: the seagulls over the player's head (at least 0.3 m
// above it), the crabs and small birds on the room's floor, Link as he is.
// The view delta of one actor (index i), or of the anchored world lifted by dy metres.
// The ambience's own size: everything 0.35 of the world's scale about where it is (half of 1.0.3's;
// Tamaño del ambiente on top); the Helmaroc King, a giant, far smaller (some 2 m across)
const float kAmbientSize = 0.35f;
const float kGullSize = 0.5f * kAmbientSize;  // the seagulls are large in the game: half of the rest (1.2.4)
const float kHelmarocSize = 0.12f;
// the forest fireflies (1.1.2): twice the ambience's size (the game's model is some 10 units across,
// 3 cm at 0.35; without its halo it would hardly be seen)
const float kFireflySize = 0.7f;
// the Great Fairy (some 1 m tall in the room) and Valoo (some 1.5 m long), 1.1.2
const float kBigelfSize = 0.10f;
const float kValooSize = 0.06f;
float ambientFacingSize(int kind) {
    return kind == 5 ? kHelmarocSize : kind == 8 ? kBigelfSize : kind == 9 ? kValooSize : kAmbientSize;
}
bool ambientFacing(int kind) { return kind == 5 || kind == 6 || kind == 8 || kind == 9 || kind == 10; }

void ambientDelta(const float p[3], const float d[3], Mtx out, float size = kAmbientSize) {
    // moved by d, sized `size` about where it lands
    float r[3];
    xform(sAmbient.stageWorld, p, r);
    M4 lift = identity();
    for (int i = 0; i < 3; i++) {
        lift.m[i][i] = size;
        lift.m[i][3] = (r[i] + d[i]) - size * r[i];
    }
    toMtx(mul(mul(mul(sAmbient.headStage, lift), sAmbient.stageWorld), sAmbient.worldView), out);
}

// The game camera's axes now, scaled: its heading to the room's -z (1.0.8), sc metres per game unit
M4 ambientCameraAxes(float sc) {
    float r[3], u[3], b[3];
    axes(sAmbient.camYaw, r, u, b);
    M4 m = identity();
    for (int col = 0; col < 3; col++) {
        m.m[0][col] = r[col] * sc;
        m.m[1][col] = u[col] * sc;
        m.m[2][col] = b[col] * sc;
    }
    return m;
}

// The characters, the animals and the Helmaroc King (kinds 6 and 5), 1.0.8: turned as the game camera
// sees them now (its heading the room's -z), so they face the player as they face the camera.
// Where each stands (stage space): a character or an animal about the anchor as the camera sees it
// about Link (its offset from him turned with the camera, at its own size, within 1.2 m), on the
// room's floor, then the hand's move; the Helmaroc King 1.8 m in front of the head, a little above the
// eyes, where the head looked when it showed (it keeps that place while the scene lasts).
// keep: the Helmaroc King's or the giant's place taken for good (the draw's); the log's call (false)
// only reads where it would go (1.1.2: it ran before the actor first drew and fixed its place then)
void ambientFacingAt(int kind, const float p[3], float at[3], bool keep = true) {
    if (kind == 5) {
        if (!sAmbient.kingPlaced) {
            const float* h = sAmbient.headPos;
            const float* f = sAmbient.headFwd;
            at[0] = h[0] + 1.8f * f[0];
            at[1] = h[1] + 0.15f;
            at[2] = h[2] + 1.8f * f[2];
            if (keep) {
                memcpy(sAmbient.kingAt, at, sizeof(sAmbient.kingAt));
                sAmbient.kingPlaced = true;
            }
            return;
        }
        memcpy(at, sAmbient.kingAt, sizeof(sAmbient.kingAt));
        return;
    }
    if (kind == 10) {
        // the item Link is given: 0.8 m in front of the head, 0.3 m under the eyes (its origin its middle)
        if (!sAmbient.itemPlaced) {
            const float* h = sAmbient.headPos;
            const float* f = sAmbient.headFwd;
            at[0] = h[0] + 0.8f * f[0];
            at[1] = h[1] - 0.3f;
            at[2] = h[2] + 0.8f * f[2];
            if (keep) {
                memcpy(sAmbient.itemAt, at, sizeof(sAmbient.itemAt));
                sAmbient.itemPlaced = true;
            }
            return;
        }
        memcpy(at, sAmbient.itemAt, sizeof(sAmbient.itemAt));
        return;
    }
    if (kind == 8 || kind == 9) {
        // the Great Fairy or Valoo: 2.2 m in front of the head, on the room's floor (their origin is at
        // their feet, the fairy's in her fountain's water)
        if (!sAmbient.giantPlaced) {
            const float* h = sAmbient.headPos;
            const float* f = sAmbient.headFwd;
            at[0] = h[0] + 2.2f * f[0];
            at[2] = h[2] + 2.2f * f[2];
            if (keep) {
                sAmbient.giantAt[0] = at[0], sAmbient.giantAt[2] = at[2];
                sAmbient.giantPlaced = true;
            }
        } else {
            at[0] = sAmbient.giantAt[0], at[2] = sAmbient.giantAt[2];
        }
        at[1] = sAmbient.floorY;
        return;
    }
    const float reach = 1.2f;
    const M4 rot = ambientCameraAxes(kAmbientSize * sAmbient.k);
    const float o[3] = {p[0] - sAmbient.link.x, 0.0f, p[2] - sAmbient.link.z};
    float vx = rot.m[0][0] * o[0] + rot.m[0][2] * o[2], vz = rot.m[2][0] * o[0] + rot.m[2][2] * o[2];
    const float l = std::sqrt(vx * vx + vz * vz);
    if (l > reach) vx *= reach / l, vz *= reach / l;
    const float* m = sAmbient.screenMid;
    const float local[3] = {m[0] + vx, m[1], m[2] + vz};
    xform(sAmbient.moved, local, at);
    at[1] = sAmbient.floorY;
}

// Its view delta: the camera's axes at `size` of the anchored world's scale (with the hand's turn and
// size), its origin p at `at`
void ambientFacingDelta(const float p[3], const float at[3], Mtx out, float size) {
    M4 m = mul(sAmbient.moved, ambientCameraAxes(size * sAmbient.k));
    for (int row = 0; row < 3; row++)
        m.m[row][3] = at[row] - (m.m[row][0] * p[0] + m.m[row][1] * p[1] + m.m[row][2] * p[2]);
    toMtx(mul(mul(sAmbient.headStage, m), sAmbient.worldView), out);
}

// Where an actor goes in the room (the move from where the anchored world puts it, metres): what is far
// in the game is brought near, keeping its direction, so it stays within the ambience's range. The
// seagulls in a ring 0.6-1.6 m around the head, 0.3-0.8 m over it; the crabs and small birds within
// 1 m of the screen's middle, on the room's floor; the forest fireflies floating around the head, in a
// ring 0.5-1.5 m from it, from 0.4 m below the eyes to 0.3 m above them (the characters, the animals and
// the Helmaroc King: ambientFacingAt).
// 2.5: by groups (ambientGroups): each kind's group (the seagulls, the floor's crabs and small birds, the fireflies)
// has its middle placed that way, and each actor keeps its offset from it at the scale of its own model (the gaps
// between them as the game's, to their size); before, each was brought into the ring alone, and those in the same
// direction at another distance or height (the seagulls following the boat) landed on one another.
void ambientPlaceRoom(int kind, const float r[3], float out[3]) {
    out[0] = r[0], out[1] = r[1], out[2] = r[2];
    if (kind == 0 || kind == 1) {
        const float* h = sAmbient.headPos;
        float vx = r[0] - h[0], vz = r[2] - h[2];
        const float l = std::sqrt(vx * vx + vz * vz);
        if (l < 1e-3f) vx = 0.0f, vz = -1.0f;
        // (vx, vz) is already a unit vector when right under the head (1.1.2: it was divided by 1e-3)
        const float ring = std::clamp(0.6f + 0.05f * l, 0.6f, 1.6f) / (l < 1e-3f ? 1.0f : l);
        out[0] = h[0] + vx * ring;
        out[1] = h[1] + 0.3f + std::clamp(0.05f * (r[1] - h[1]), 0.0f, 0.5f);
        out[2] = h[2] + vz * ring;
    } else if (kind == 2 || kind == 3) {
        const float reach = 1.0f;
        const float* m = sAmbient.screenMid;
        float vx = r[0] - m[0], vz = r[2] - m[2];
        const float l = std::sqrt(vx * vx + vz * vz);
        const float f = l > reach ? reach / l : 1.0f;
        out[0] = m[0] + vx * f;
        out[1] = sAmbient.floorY;  // on the room's floor
        out[2] = m[2] + vz * f;
    } else if (kind == 7) {
        // its height over the game's ground (some 50 units, swaying) kept, small, about the eyes
        const float* h = sAmbient.headPos;
        float vx = r[0] - h[0], vz = r[2] - h[2];
        const float l = std::sqrt(vx * vx + vz * vz);
        if (l < 1e-3f) vx = 0.0f, vz = -1.0f;
        const float ring = std::clamp(0.5f + 0.1f * l, 0.5f, 1.5f) / (l < 1e-3f ? 1.0f : l);
        out[0] = h[0] + vx * ring;
        out[1] = h[1] - 0.1f + std::clamp(0.1f * (r[1] - h[1]), -0.3f, 0.4f);
        out[2] = h[2] + vz * ring;
    }
}

// 2.5: the groups: 0 the seagulls (kinds 0, 1), 1 the floor's (2, 3), 2 the forest fireflies (7)
int ambientGroupOf(int kind) { return kind == 0 || kind == 1 ? 0 : kind == 2 || kind == 3 ? 1 : kind == 7 ? 2 : -1; }
struct AmbientGroup {
    bool valid = false;
    float mid[3] = {0, 0, 0};  // the group's middle where the anchored world puts it (the room)
    float at[3] = {0, 0, 0};   // and where it goes
    float s = 1.0f;            // the offsets' scale from the middle
};
AmbientGroup sGroups[3];
constexpr float kGroupSpread[3] = {1.0f, 0.9f, 0.9f};  // m: the farthest from the middle, at most

// Each group's middle, where it goes and its offsets' scale, for this frame's actors (sAmbient.pos)
void ambientGroups() {
    float sum[3][3] = {};
    int n[3] = {};
    float rs[25][3];
    for (int j = 0; j < sAmbient.nActors; j++) {
        xform(sAmbient.stageWorld, sAmbient.pos[j], rs[j]);
        const int g = ambientGroupOf(sAmbient.kinds[j]);
        if (g < 0) continue;
        for (int c = 0; c < 3; c++) sum[g][c] += rs[j][c];
        n[g]++;
    }
    for (int g = 0; g < 3; g++) {
        AmbientGroup& G = sGroups[g];
        G.valid = n[g] > 0;
        if (!G.valid) continue;
        for (int c = 0; c < 3; c++) G.mid[c] = sum[g][c] / n[g];
        ambientPlaceRoom(g == 0 ? 0 : g == 1 ? 2 : 7, G.mid, G.at);
        // the models' own scale (the gaps as the game's to their size), less when the group would spread too far
        float far = 0.0f;
        for (int j = 0; j < sAmbient.nActors; j++) {
            if (ambientGroupOf(sAmbient.kinds[j]) != g) continue;
            const float dx = rs[j][0] - G.mid[0], dy = g == 1 ? 0.0f : rs[j][1] - G.mid[1], dz = rs[j][2] - G.mid[2];
            far = std::max(far, std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        const float size = g == 0 ? kGullSize : g == 1 ? kAmbientSize : kFireflySize;
        G.s = far * size > kGroupSpread[g] ? kGroupSpread[g] / far : size;
    }
}

void ambientPlace(int kind, const float p[3], float d[3]) {
    float r[3];
    xform(sAmbient.stageWorld, p, r);
    d[0] = d[1] = d[2] = 0.0f;
    const int g = ambientGroupOf(kind);
    if (g < 0) return;
    const AmbientGroup& G = sGroups[g];
    float to[3];
    if (!G.valid) {
        ambientPlaceRoom(kind, r, to);
    } else {
        for (int c = 0; c < 3; c++) to[c] = G.at[c] + G.s * (r[c] - G.mid[c]);
        if (g == 1) to[1] = sAmbient.floorY;  // on the room's floor, all of them
        const float* h = sAmbient.headPos;
        if (g == 0) to[1] = std::max(to[1], h[1] + 0.15f);  // never at the eyes
        if (g != 1) {
            // never in the head: 0.35 m from it at least, on the ground
            const float vx = to[0] - h[0], vz = to[2] - h[2], l = std::sqrt(vx * vx + vz * vz);
            const float minL = 0.35f;
            if (l < minL) {
                const float ux = l > 1e-3f ? vx / l : 0.0f, uz = l > 1e-3f ? vz / l : -1.0f;
                to[0] = h[0] + ux * minL, to[2] = h[2] + uz * minL;
            }
        }
    }
    for (int c = 0; c < 3; c++) d[c] = to[c] - r[c];
}

// The weather's particles around the player (1.0.8): their own middle (`mid`, the world) at the head
// (lifted by `lift` metres), the game camera's axes now (its heading the room's -z, as the picture
// shows them), kw metres per game unit.
void ambientCenteredDelta(const float mid[3], Mtx out, float kw, float lift = 0.0f) {
    M4 m = ambientCameraAxes(kw);
    for (int row = 0; row < 3; row++)
        m.m[row][3] = sAmbient.headPos[row] + (row == 1 ? lift : 0.0f) -
                      (m.m[row][0] * mid[0] + m.m[row][1] * mid[1] + m.m[row][2] * mid[2]);
    toMtx(mul(mul(sAmbient.headStage, m), sAmbient.worldView), out);
}

// The wind lines' middle: their emitters' (the normal group), smoothed (half-life 0.5 s: one born or
// gone moves it a little), else the camera's eye. The game makes them 40 m ahead of the camera, 10 m up,
// moved upwind, so the camera's eye is not their middle.
void ambientWindMid(const float eye[3], float out[3]) {
    float sum[3] = {0.0f, 0.0f, 0.0f};
    int n = 0;
    if (JPAEmitterManager* mng = dPa_control_c::getEmitterManager())
        for (JSULink<JPABaseEmitter>* l = mng->mEmtrGroup[0].getFirst(); l != nullptr; l = l->getNext()) {
            JPABaseEmitter* e = l->getObject();
            if (e->getPcUserID() != dPa_name::ID_AK_JN_WINDLINE00) continue;
            JGeometry::TVec3<f32> t;
            e->getGlobalTranslation(t);
            sum[0] += t.x, sum[1] += t.y, sum[2] += t.z;
            n++;
        }
    const uint64_t now = nowNs();
    if (n == 0) {
        if (!sAmbient.windMidValid) memcpy(sAmbient.windMid, eye, sizeof(sAmbient.windMid));
    } else {
        const float m[3] = {sum[0] / n, sum[1] / n, sum[2] / n};
        const float dx = m[0] - sAmbient.windMid[0], dy = m[1] - sAmbient.windMid[1], dz = m[2] - sAmbient.windMid[2];
        const float a = !sAmbient.windMidValid || dx * dx + dy * dy + dz * dz > kSnapDistance * kSnapDistance
                            ? 1.0f
                            : blend((now - sAmbient.windMidNs) * 1e-9, 0.5f);
        for (int i = 0; i < 3; i++) sAmbient.windMid[i] += (m[i] - sAmbient.windMid[i]) * a;
        sAmbient.windMidValid = true;
    }
    sAmbient.windMidNs = now;
    memcpy(out, sAmbient.windMid, sizeof(sAmbient.windMid));
}

constexpr float kHousiSize = 1.5f;  // the spores in the room: their quads this many times as large (2.5: half of 3)
constexpr float kMoyaAlpha = 1.5f;   // the moya mist in the room: its alpha this much of the game's
constexpr float kMoyaLift = -0.6f;   // and its middle this far from the eyes (metres, below them)

// The game's flowers in the room (ambient_flowers, 1.2.6), as its characters: each flower the game shows takes a
// place about the anchor when it first shows (its offset from Link as the camera sees it, within reach, on the
// floor, at their size), and stays there while it is on the game's screen. Their matrices are the room's own: the
// view delta is only the head's move.
void ambientFlowers() {
    constexpr int kMax = 48;
    constexpr u32 kLostFrames = 15;  // off the screen this long: its place is free
    struct Place {
        const void* id;
        float x, z, yaw;
        unsigned char kind;
        u32 seen;
    };
    static Place sPlaces[kMax];
    static int sStay = -1;
    static u32 sFrame = 0;
    const int stay = dComIfGp_roomControl_getStayNo();
    if (stay != sStay) {
        sStay = stay;
        memset(sPlaces, 0, sizeof(sPlaces));
    }
    sFrame++;
    PcVrFlower shown[kMax];
    const int nShown = pc_vr_flowers_visible(shown, kMax);
    for (int i = 0; i < nShown; i++) {
        Place* place = nullptr;
        Place* free = nullptr;
        for (Place& p : sPlaces) {
            if (p.id == shown[i].id) place = &p;
            if (p.id == nullptr && free == nullptr) free = &p;
        }
        if (place == nullptr && free != nullptr) {
            const float w[3] = {shown[i].x, shown[i].y, shown[i].z};
            float at[3];
            ambientFacingAt(6, w, at);
            place = free;
            place->id = shown[i].id;
            place->x = at[0], place->z = at[2];
            place->yaw = (float)(((uintptr_t)shown[i].id >> 4) % 628) * 0.01f;
        }
        if (place != nullptr) {
            place->seen = sFrame;
            place->kind = shown[i].kind;
        }
    }
    static Mtx sMtx[kMax];
    static unsigned char sKinds[kMax];
    int n = 0;
    const float k = kAmbientSize * sAmbient.k;
    for (Place& p : sPlaces) {
        if (p.id == nullptr) continue;
        if (sFrame - p.seen > kLostFrames) {
            p.id = nullptr;
            continue;
        }
        const float c = std::cos(p.yaw) * k, sn = std::sin(p.yaw) * k;
        Mtx& m = sMtx[n];
        m[0][0] = c, m[0][1] = 0.0f, m[0][2] = sn, m[0][3] = p.x;
        m[1][0] = 0.0f, m[1][1] = k, m[1][2] = 0.0f, m[1][3] = sAmbient.floorY;
        m[2][0] = -sn, m[2][1] = 0.0f, m[2][2] = c, m[2][3] = p.z;
        sKinds[n++] = p.kind;
    }
    if (n == 0) return;
    Mtx d;
    toMtx(sAmbient.headStage, d);
    AuroraSetViewDelta(&d[0][0], sAmbient.projFrom, sAmbient.projTo);
    pc_vr_flowers_draw(sMtx, sKinds, n);
    j3dSys.reinitGX();
}

void pc_vr_ambient_draw(void) {
    // the painter runs after the game frame's counter has moved on (fapGm_Execute): the packets taken
    // in this frame's actor draws are one count behind
    if (!sAmbient.on) return;
    sAmbient.paints++;
    const bool packets = sAmbient.recN > 0 && (u32)(g_Counter.mCounter0 - sAmbient.recFrame) <= 1;
    if (!packets) sAmbient.stale++;
    if (!packets && sAmbient.testLink) return;
    view_class* view = dComIfGd_getView();
    if (view == nullptr) {
        sAmbient.noView++;
        return;
    }
    sAmbient.drawn++;
    if (sAmbient.placed) ambientGroups();  // 2.5: the groups' places for this frame's actors
    GXSetProjection(view->mProjMtx, GX_PERSPECTIVE);
    // the window's see-through and clip plane would cut the ambience: off meanwhile
    if (sSeeOn) AuroraSetSeeThrough(nullptr);
    if (sClipOn) AuroraSetClipPlane(nullptr);
    if (sPopClipOn) AuroraSetPopoutClip(nullptr, 0.0f);
    AuroraSetViewDelta(&sAmbient.delta[0][0], sAmbient.projFrom, sAmbient.projTo);
    AuroraSetAmbient(true);
    j3dSys.reinitGX();
    const void* deltaActor = nullptr;
    const uint64_t nowLog = nowNs();
    if (sAmbient.placed && nowLog - sAmbient.placeLogNs > 5000000000ull) {
        sAmbient.placeLogNs = nowLog;
        for (int j = 0; j < sAmbient.nActors && j < 6; j++) {
            float r[3], mv[3];
            if (ambientFacing(sAmbient.kinds[j])) {
                ambientFacingAt(sAmbient.kinds[j], sAmbient.pos[j], r, false);
            } else {
                xform(sAmbient.stageWorld, sAmbient.pos[j], r);
                ambientPlace(sAmbient.kinds[j], sAmbient.pos[j], mv);
                for (int c = 0; c < 3; c++) r[c] += mv[c];
            }
            pc::writef(STDERR_FILENO,
                       "[vr] ambient place: kind %d at (%.2f, %.2f, %.2f) m from the head, %.2f m from the screen's "
                       "middle; %.4f m per unit" "\n",
                       sAmbient.kinds[j], r[0] - sAmbient.headPos[0], r[1] - sAmbient.headPos[1],
                       r[2] - sAmbient.headPos[2],
                       std::sqrt((r[0] - sAmbient.screenMid[0]) * (r[0] - sAmbient.screenMid[0]) +
                                 (r[1] - sAmbient.screenMid[1]) * (r[1] - sAmbient.screenMid[1]) +
                                 (r[2] - sAmbient.screenMid[2]) * (r[2] - sAmbient.screenMid[2])),
                       sAmbient.k);
        }
    }
    for (int i = 0; packets && i < sAmbient.recN; i++) {
        // anchored in the room: each actor's own lift
        const void* who = sAmbient.rec[i].actor;
        int a = -1;
        for (int j = 0; j < sAmbient.nActors && who != deltaActor; j++)
            if (sAmbient.actors[j] == who) a = j;
        if (sAmbient.placed && a >= 0) {
            Mtx d;
            if (ambientFacing(sAmbient.kinds[a])) {
                float at[3];
                ambientFacingAt(sAmbient.kinds[a], sAmbient.pos[a], at);
                ambientFacingDelta(sAmbient.pos[a], at, d, ambientFacingSize(sAmbient.kinds[a]));
            } else {
                float mv[3];
                ambientPlace(sAmbient.kinds[a], sAmbient.pos[a], mv);
                const int kind = sAmbient.kinds[a];
                ambientDelta(sAmbient.pos[a], mv, d, kind == 7 ? kFireflySize : kind == 0 || kind == 1 ? kGullSize : kAmbientSize);
            }
            AuroraSetViewDelta(&d[0][0], sAmbient.projFrom, sAmbient.projTo);
            deltaActor = who;
        }
        J3DMatPacket* mat = sAmbient.rec[i].mat;
        J3DShapePacket* shape = sAmbient.rec[i].shape;
        if (mat == nullptr || shape == nullptr || mat->getMaterial() == nullptr || shape->getShape() == nullptr) continue;
        j3dSys.setTexture(mat->getTexture());
        j3dSys.setMatPacket(mat);
        mat->getMaterial()->load();
        shape->getShape()->loadPreDrawSetting();
        if (shape->getDisplayListObj() != nullptr) shape->getDisplayListObj()->callDL();
        shape->drawFast();
        shape->getShape()->resetVcdVatCache();
    }
    if (!sAmbient.testLink) {
        // the weather's seagulls and wind lines (JPA, the normal group), their emitters alone
        JPADrawInfo info(view->mViewMtx, 45.0f, 1.218f);
        info.setFovy(view->mFovy);
        info.setAspect(view->mAspect);
        // the camera's eye, and where it looks (the game's own middle for its rain: 7 m ahead)
        const float eye[3] = {sAmbient.worldView.m[0][3], sAmbient.worldView.m[1][3], sAmbient.worldView.m[2][3]};
        float look[3] = {view->mLookat.mCenter.x - view->mLookat.mEye.x, view->mLookat.mCenter.y - view->mLookat.mEye.y,
                         view->mLookat.mCenter.z - view->mLookat.mEye.z};
        {
            const float l = std::sqrt(look[0] * look[0] + look[1] * look[1] + look[2] * look[2]);
            for (int i = 0; i < 3; i++)
                look[i] = l > 1e-3f ? look[i] / l : -sAmbient.worldView.m[i][2];  // else the view's forward
        }
        // the weather's seagulls (made in a ring around the game camera's eye): around the head, 0.6 m
        // over it
        if (sAmbient.placed) {
            Mtx d;
            ambientCenteredDelta(eye, d, 0.0012f * kGullSize, 0.6f);  // the far seagulls
            AuroraSetViewDelta(&d[0][0], sAmbient.projFrom, sAmbient.projTo);
        } else {
            AuroraSetViewDelta(&sAmbient.delta[0][0], sAmbient.projFrom, sAmbient.projTo);
        }
        pc_vr_ambient_jpa = dPa_name::ID_AK_JN_KAMOME00;
        dComIfGp_particle_draw(&info);
        // the wind lines: their middle at the player's head
        if (sAmbient.placed) {
            Mtx d;
            float mid[3];
            ambientWindMid(eye, mid);
            ambientCenteredDelta(mid, d, 0.0005f);
            AuroraSetViewDelta(&d[0][0], sAmbient.projFrom, sAmbient.projTo);
        }
        pc_vr_ambient_jpa = dPa_name::ID_AK_JN_WINDLINE00;
        dComIfGp_particle_draw(&info);
        pc_vr_ambient_jpa = 0;
        // the weather's rain, snow and spores or ash (dKankyo's packets, drawn around the camera's eye):
        // around the player, 0.002 m per unit, while the game has them. 1.1.2: each only while its
        // initialised flag is set, as the game's own draw checks it (d_kankyo_wether.cpp): the game
        // deletes a packet when it ends without clearing its pointer
        const bool rain = g_env_light.mbRainInitialized && g_env_light.mRainCount > 0 && g_env_light.mpRainPacket != nullptr;
        const bool snow = g_env_light.mbSnowInitialized && g_env_light.mSnowCount > 0 && g_env_light.mpSnowPacket != nullptr;
        const bool housi =
            g_env_light.mbHousiInitialized && g_env_light.mHousiCount > 0 && g_env_light.mpHousiPacket != nullptr;
        const bool moya = g_env_light.mMoyaInitialized && g_env_light.mpMoyaPacket != nullptr &&
                          g_env_light.mpMoyaPacket->mCount > 0;
        if (sAmbient.placed && (rain || snow || housi || moya)) {
            // each its middle (dKy_set_eyevect_calc2's, as the game makes it: ahead of the camera's eye,
            // the rain 7 m and 6 m along its pitch, the snow 5 m, the spores or ash 8 m) at the player's head
            auto centred = [&](float ahead, float up, float kw = 0.002f, float lift = 0.0f) {
                const float mid[3] = {view->mLookat.mEye.x + look[0] * ahead, view->mLookat.mEye.y + look[1] * up,
                                      view->mLookat.mEye.z + look[2] * ahead};
                Mtx d;
                ambientCenteredDelta(mid, d, kw, lift);
                AuroraSetViewDelta(&d[0][0], sAmbient.projFrom, sAmbient.projTo);
                j3dSys.reinitGX();
            };
            if (rain) centred(700.0f, 600.0f), g_env_light.mpRainPacket->draw();
            if (snow) centred(500.0f, 500.0f), g_env_light.mpSnowPacket->draw();
            if (housi) {
                // the spores (the Forbidden Woods' green and blue motes, kytag00's housi): the game's
                // quads are 6 units across, 12 mm at the room's scale, too small to be seen around the
                // player: drawn kHousiSize times as large, without their shadows on the ground (1.1.1)
                static bool sHousiLogged = false;
                if (!sHousiLogged) {
                    sHousiLogged = true;
                    pc::writef(STDERR_FILENO, "[vr] ambient: the spores (%d) in the room, %.0f times as large\n",
                               g_env_light.mHousiCount, kHousiSize);
                }
                centred(800.0f, 800.0f);
                pc_vr_housi_size = kHousiSize;
                g_env_light.mpHousiPacket->draw();
                pc_vr_housi_size = 1.0f;
            }
            if (moya) {
                // the moya mist (1.1.2: dKankyo_cloud_Packet, drawCloudShadow): up to 100 sprites 8 m
                // across, within 20 m of a middle 15 m ahead of the camera, no depth test. At the rain's
                // scale it would fill the room: half of it (the sprites 0.8 m across, within 2 m), its
                // middle kMoyaLift below the eyes, and only the sprites between that middle's height and
                // the room's floor (their lower edge on it at most): a mist about the legs, never in
                // front of the eyes. Each sprite at kMoyaAlpha of its alpha (the game's are 4% to 7%,
                // made to pile up many deep in front of the camera; fewer pile up below the head)
                const float moyaKw = 0.001f;
                const float midY = view->mLookat.mEye.y + look[1] * 1500.0f;
                const float deepest = (sAmbient.headPos[1] - sAmbient.floorY) - 0.4f + kMoyaLift;  // metres
                pc_vr_moya_top = midY;
                pc_vr_moya_bottom = midY - std::max(0.0f, deepest) / moyaKw;
                static bool sMoyaLogged = false;
                if (!sMoyaLogged) {
                    sMoyaLogged = true;
                    pc::writef(STDERR_FILENO, "[vr] ambient: the mist (%d) in the room, %.2f to %.2f m below the "
                               "eyes, %.0f%% of its alpha\n",
                               (int)g_env_light.mpMoyaPacket->mCount, -kMoyaLift, -kMoyaLift + std::max(0.0f, deepest),
                               kMoyaAlpha * 100.0f);
                }
                centred(1500.0f, 1500.0f, moyaKw, kMoyaLift);
                pc_vr_moya_room = 1;
                pc_vr_moya_alpha = kMoyaAlpha;
                g_env_light.mpMoyaPacket->draw();
                pc_vr_moya_alpha = 1.0f;
                pc_vr_moya_room = 0;
            }
            j3dSys.reinitGX();
            GXSetProjection(view->mProjMtx, GX_PERSPECTIVE);
        }
        GXSetProjection(view->mProjMtx, GX_PERSPECTIVE);
    }
    if (sAmbient.flowers && sAmbient.placed) ambientFlowers();
    AuroraSetAmbient(false);
    // the paint's own view delta again: the window's, or 60 fps's (or none)
    if (s.on) {
        AuroraSetViewDelta(&s.delta[0][0], s.projFrom, s.projTo);
    } else {
        pc_fps60_view_restore();
    }
    if (sSeeOn) AuroraSetSeeThrough(sSeeParams);
    if (sClipOn) AuroraSetClipPlane(sClipPlane);
    if (sPopClipOn) AuroraSetPopoutClip(sPopClip, sPopDepth);
}

#else
void pc_vr_ambient_record(void*, void*) {}
int pc_vr_ambient_is(const void*) { return 0; }
int pc_vr_ambient_jpa_kept(unsigned short) { return 0; }
void pc_vr_ambient_draw(void) {}

bool pc_vr_view_begin(view_class*) { return false; }
void pc_vr_view_end(void) {}
void pc_vr_sky_begin(void) {}
void pc_vr_sky_end(void) {}
void pc_vr_setting(const char*, const char*) {}
void pc_vr_reset_position(void) {}
bool pc_vr_paused(void) { return false; }
bool pc_vr_value(const char*, char*, int) { return false; }
const char* pc_vr_perf_preset(void) { return ""; }
int pc_vr_resolution(int*) { return -1; }
float pc_vr_eye_aspect(float) { return 0.0f; }
int pc_vr_laser(float*, float*) { return 0; }
int pc_vr_immersive(void) { return 0; }
int pc_vr_hand_aim(void) { return 0; }
int pc_vr_laser_aim(void) { return 0; }
void pc_vr_gpu_gate(void) {}
void pc_vr_laser_hit(float) {}
const char* pc_vr_resolution_key(void) { return "resolution"; }
void pc_vr_menu_state(bool, float, float, bool) {}
int pc_vr_panel_frame(void) { return 0; }
int pc_vr_clip_sphere(const f32[3][4], const Vec*, f32) { return -1; }
int pc_vr_clip_box(const f32[3][4], const Vec*, const Vec*) { return -1; }
int pc_vr_clip_model(J3DModel*) { return -1; }

#endif
