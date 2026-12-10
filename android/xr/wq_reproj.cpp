// Reprojection with depth (wq_reproj.h): the eyes' projection layer of the window, the diorama and the immersive
// mode drawn again at every headset frame for where the eyes are now.
//
// The depth's convention (Aurora patch 0042, include/aurora/xr.h AuroraXrFrame.depth): RGBA8, both eyes side by
// side (left | right), each half of the eye's picture a side, row 0 the picture's top; per texel
//   v = (R * 255 * 256 + G * 255) / 65535   and   1 / distance = v / AURORA_XR_DEPTH_REF
// with distance along the eye's view axis (the eye's -z) in metres of the room; v 0 = nothing drawn (infinitely
// far). That inverse distance is exactly the w of the point in the eye's space scaled by its distance,
//   (tanX, tanY, -1, 1 / distance) ~ (tanX * distance, tanY * distance, -distance, 1),
// so a texel with no data (w 0) is a direction: it only turns with the eye. The grid's vertex shader takes that
// homogeneous point straight through clipFromSource = projection(now) * view(now) * pose(drawn), one matrix per eye
// computed here: no per-pixel work besides sampling the colour.
//
// Lifetimes: the depth's AHardwareBuffer is Aurora's (its slot's, as the colour's); copyNewestFrame takes its own
// reference with the frame's (acquire when taken, release once the copy is submitted) and imports it here once
// (an EGLImage holding one more reference, dropped with the oldest of six, as wq_xr.cpp's textureFor, or when
// reprojection is turned off). Its sync file is waited for (on the GPU) with the colour's before the copy reads it,
// and the copy's fence (wq_xr.cpp pendingRead) covers these reads too before Aurora gets the slot back.
#include "wq_reproj.h"

#include <aurora/xr.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

namespace wqr {
namespace {

void rlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void rlog(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[xr] reprojection: %s\n", line);
    fflush(stderr);
}

uint64_t nowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

constexpr int kGridX = 160, kGridY = 90;  // the fixed grid's vertices per eye (reprojection_grid 0, as 2.1)
// the fine grid (reprojection_grid 1): a vertex every kFineStep texels of the eye's depth (more for a depth over
// kFineSpan texels on a side, so it stays about 300 x 300 at most), on their centres
constexpr int kFineStep = 3, kFineSpan = 300;
// 2.5: and at most about kFineVerts vertices an eye whatever its shape: with eye_aspect the eyes are nearly square, and
// 300 on the long side gave 110-158 thousand triangles an eye (65-80 thousand before), 1.4-2.2 ms a headset frame
constexpr int kFineVerts = 45000;
// 2.5: no new picture and the eyes within kReuseM of where the last pass put them (mode 1: only their position is
// reprojected): the last pass's image shown again, not drawn anew (the compositor turns it to the eye as before).
// 0.5 mm moves a point 1 m away by ~0.03 degrees, well under a pixel
constexpr float kReuseM = 0.0005f;
constexpr float kNear = 0.01f;            // m: nearer than this is clipped
constexpr int kQueries = 4;               // GPU timer queries in flight
constexpr float kWiden = 1.1f;            // mode 2: the drawn frustum's tangents widened by this about its middle
constexpr uint64_t kLogEveryNs = 5000000000ull;

struct Imported {  // an Aurora depth buffer as a GL texture (and a framebuffer to blit from)
    AHardwareBuffer* buffer = nullptr;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint fbo = 0;
};

struct GridShape {  // the grid's uniforms (WQR_GRID_GLSL), in each program that has it
    GLint n = -1, fine = -1, t = -1, halfPx = -1;
};

// The grid's vertices per eye (both eyes the same): the fixed 160 x 90 (2.1's), or the fine one on the depth's
// texel centres (WQR_GRID_GLSL's gridG): its outer ring, the picture's first and last pixel centres, and between them
// the depth's texel centres t0, t0 + step, ... (columns from the left, rows from the bottom)
struct GridDims {
    bool fine = false;
    int nx = 0, ny = 0;
    int t0x = 0, t0y = 0, step = 0;
    bool operator==(const GridDims& o) const {
        return fine == o.fine && nx == o.nx && ny == o.ny && t0x == o.t0x && t0y == o.t0y && step == o.step;
    }
    bool operator!=(const GridDims& o) const { return !(*this == o); }
};

struct GridLocs {  // a grid program's uniforms (-1: the program has none such)
    GridShape shape;
    GLint clip = -1, tan = -1, depthRect = -1, eye = -1, halfTexel = -1;
    GLint refine = -1, rayA = -1, rayM = -1;
    GLint window = -1, winPlane = -1, winO = -1, winM = -1, winHalf = -1;
};

struct State {
    Egl egl{};
    bool ready = false;
    int mode = 0;
    // the newest frame's eyes: colour (as the screen's swapchain gets it: premultiplied, sRGB-encoded in an sRGB
    // texture when the swapchains are) and depth (Aurora's, as it is)
    GLuint colorTex = 0, colorFbo = 0;
    uint32_t eyeW = 0, eyeH = 0;
    bool colorSrgb = false;
    GLuint depthTex = 0, depthFbo = 0;
    uint32_t depthW = 0, depthH = 0;
    std::vector<Imported> imports;
    bool pendingColor = false, pendingDepth = false;
    bool valid = false;
    uint32_t tag = 0;
    XrPosef capPose[2]{};   // the captured frame's eyes as it was drawn for them (commit), and its frustum
    XrFovf capFov{};
    bool capWindow = false;  // the captured frame is a window's with its mask: its window's pose and half size
    XrPosef capWindowPose{};
    float capWindowHalf[2] = {0.0f, 0.0f};
    uint32_t importFails = 0;  // depth buffers that could not be imported (logged at the first, then every 600)
    // the output: one swapchain both eyes wide, a depth buffer for the grid's folds, the grid
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    uint32_t outW = 0, outH = 0;
    bool outSrgb = false;
    GLuint outFbo = 0, depthRb = 0;
    GLuint prog = 0, vao = 0, ibo = 0;
    GLsizei indexCount = 0;
    GLenum indexType = GL_UNSIGNED_SHORT;
    // reprojection_grid (1 by default, as xr.ini's): 0 the fixed 160 x 90 grid (as 2.1), 1 the fine one on the
    // depth's texel centres; `grid` the one the index buffer holds (nx 0: none yet)
    int gridMode = 1;
    GridDims grid;
    GridLocs base;  // the grid's program (kVs, kFs)
    int refine = 0;  // reprojection_refine (0 by default, as xr.ini's): 0 off, 1 on, 2 the unconverged in magenta,
                     // 3 the depth shown over the colour
    // reprojection_edges (1 by default, as xr.ini's; only with refine 0): 0 the grid alone (as 2.0), 1 the depth
    // edges in two layers (kEdgeVs, kEdgeFs over kCellFs's cells), 2 as 1 with the edges tinted
    int edges = 1;
    GLuint progEdge = 0, progCells = 0;
    GridLocs edge;  // the two layers' program
    GLint uPass = -1, uEdges = -1;
    GLint uCellTan = -1, uCellDepthRect = -1, uCellEye = -1, uCellHalfTexel = -1, uCellWindow = -1, uCellWinPlane = -1;
    GridShape cellShape;
    GLuint cellsTex = 0, cellsFbo = 0;  // the cells' depth range and farthest texel, both eyes
    int cellsW = 0, cellsH = 0;         // its size: both eyes' (nx - 1) x (ny - 1)
    bool edgeFailed = false;            // the two layers' programs could not be made: the grid alone
    // reprojection_edge_mode (WQR_EDGE_MODE_DEFAULT, as xr.ini's; only with the edges on): 0 the two layers (as
    // 2.2), 1 the fine edges (kEdgeVs's near layer once, kFineFs's search in its edge triangles), made the first
    // time they are drawn
    int edgeMode = WQR_EDGE_MODE_DEFAULT;
    GLuint progFine = 0;
    GridLocs fine;  // the fine edges' program
    GLint uFineEdges = -1;
    bool fineFailed = false;  // its program could not be made: the two layers instead
    bool cellsDirty = true;             // a new capture (or new cells): the cells to be found again
    GLuint cellQueries[kQueries] = {};  // the cells' pass timed apart (its own framebuffer)
    bool cellQueryBusy[kQueries] = {};
    int cellQueryNext = 0;
    uint64_t cellGpuNs = 0;
    uint32_t cellGpuSamples = 0, cellRuns = 0;
    bool failed = false;  // the program or the swapchain could not be made: off until turned on again
    // the pass's cost: GPU (EXT_disjoint_timer_query) or the CPU's submission
    // 2.5: the last pass drawn is in the swapchain (its last image released): what lastPass shows when a frame
    // cannot be reprojected, the screen swapchain no longer having the eyes of a captured frame
    uint32_t lastPassShown = 0;  // 2.5: lastPass's uses (since the start)
    bool lastShown = false;
    bool timer = false;
    GLuint queries[kQueries] = {};
    bool queryBusy[kQueries] = {};
    int queryNext = 0;
    uint64_t gpuNs = 0, cpuNs = 0;
    uint32_t gpuSamples = 0, drawn = 0, fallbacks = 0, captures = 0;
    // 2.5 (kReuseM): the last pass, to show again while nothing it depends on has changed
    bool lastValid = false;
    uint32_t captureSerial = 0, lastCapture = 0;  // commits, never reset (captures is the log's, every 5 s)
    XrVector3f lastEyePos[2]{};
    XrPosef lastWindow{};
    bool lastHasWindow = false;
    XrCompositionLayerProjectionView lastViews[2]{};
    uint32_t reused = 0;
    uint64_t logAt = 0;
};
State g;

// ---- matrices (row-major, points as columns) ---------------------------------------------------------------

struct M4 {
    float m[4][4];
};

M4 mul(const M4& a, const M4& b) {
    M4 r{};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) s += double(a.m[i][k]) * double(b.m[k][j]);
            r.m[i][j] = float(s);
        }
    return r;
}

// the pose as a matrix: the space from the pose's own (rotation, then translation)
M4 fromPose(const XrPosef& p) {
    const XrQuaternionf& q = p.orientation;
    M4 r{};
    r.m[0][0] = 1 - 2 * (q.y * q.y + q.z * q.z);
    r.m[0][1] = 2 * (q.x * q.y - q.w * q.z);
    r.m[0][2] = 2 * (q.x * q.z + q.w * q.y);
    r.m[1][0] = 2 * (q.x * q.y + q.w * q.z);
    r.m[1][1] = 1 - 2 * (q.x * q.x + q.z * q.z);
    r.m[1][2] = 2 * (q.y * q.z - q.w * q.x);
    r.m[2][0] = 2 * (q.x * q.z - q.w * q.y);
    r.m[2][1] = 2 * (q.y * q.z + q.w * q.x);
    r.m[2][2] = 1 - 2 * (q.x * q.x + q.y * q.y);
    r.m[0][3] = p.position.x;
    r.m[1][3] = p.position.y;
    r.m[2][3] = p.position.z;
    r.m[3][3] = 1.0f;
    return r;
}

// the view (OpenXR: the inverse of the eye's pose): R^T, -R^T t
M4 viewOf(const XrPosef& p) {
    const M4 a = fromPose(p);
    M4 r{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r.m[i][j] = a.m[j][i];
    for (int i = 0; i < 3; i++) r.m[i][3] = -(a.m[0][i] * a.m[0][3] + a.m[1][i] * a.m[1][3] + a.m[2][i] * a.m[2][3]);
    r.m[3][3] = 1.0f;
    return r;
}

// the projection from the frustum's tangents, OpenGL ES clip space (x, y, z within -w..w). Its depth row puts a
// point `distance` in front at z_ndc = 1 - 2 kNear / distance: -1 at kNear, 1 at infinity (w 0: a direction),
// monotonic in between, for the depth test of the grid's folds (cleared to 1, GL_LEQUAL)
M4 projection(float l, float r, float d, float u) {
    M4 p{};
    p.m[0][0] = 2.0f / (r - l);
    p.m[0][2] = (r + l) / (r - l);
    p.m[1][1] = 2.0f / (u - d);
    p.m[1][2] = (u + d) / (u - d);
    p.m[2][2] = -1.0f;
    p.m[2][3] = -2.0f * kNear;
    p.m[3][2] = -1.0f;
    return p;
}

// ---- GL -----------------------------------------------------------------------------------------------------

GLuint compile(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint okc = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &okc);
    if (!okc) {
        char log[1024] = "";
        glGetShaderInfoLog(sh, sizeof log, nullptr, log);
        rlog("shader: %s", log);
    }
    return sh;
}

// The grid's vertices (kVs, kCellFs, kEdgeVs; after their u_depthRect): where vertex v (column, row; row 0 at the
// picture's bottom) is in its eye's picture, g (0..1, past it on the outer ring).
//  - u_gridFine 0 (reprojection_grid 0): 2.1's 160 x 90, spread evenly from -kOver to 1 + kOver, its outer ring
//    moved to ringOver when `ring` (kEdgeVs's and kCellFs's kOverEdge).
//  - u_gridFine 1: the outer ring at ringOver; then the picture's first and last pixel centres (a cell between them
//    and the ring has the edge pixel's colour alone); between those, the depth's texel centres t0, t0 + step, ...
//    (u_gridT). A vertex there reads the depth texel it is on (no half texel off, nor a beat against the grid), and
//    lands on a corner of the colour's pixels (the depth is half the colour's size): not moving, each pixel's
//    colour is sampled at its own texel's centre (the triangles' uv are exact there, not rounded to the
//    rasterizer's sub-pixel steps).
#define WQR_GRID_GLSL                                                                                              \
    R"(
uniform ivec2 u_gridN;   // vertices per eye: columns, rows
uniform int u_gridFine;  // 0: 2.1's fixed grid; 1: the fine one
uniform ivec3 u_gridT;   // the fine grid's first depth texel column and row, and its step (texels)
uniform vec2 u_halfPx;   // half a colour pixel of the eye (x, y), in [0, 1] of the eye
float fineAxis(int v, int n, float ringOver, int t0, float dEye, float halfPx) {
    if (v <= 0) return -ringOver;
    if (v >= n - 1) return 1.0 + ringOver;
    if (v == 1) return halfPx;
    if (v == n - 2) return 1.0 - halfPx;
    return (float(t0 + (v - 2) * u_gridT.z) + 0.5) / dEye;
}
vec2 gridG(ivec2 v, float ringOver, bool ring) {
    if (u_gridFine == 0) {
        vec2 cell = vec2(1.0 / float(160 - 1), 1.0 / float(90 - 1)) * (1.0 + 2.0 * 0.02);
        vec2 g = vec2(float(v.x), float(v.y)) * cell - 0.02;
        if (ring) {
            if (v.x == 0) g.x = -ringOver;
            else if (v.x == 160 - 1) g.x = 1.0 + ringOver;
            if (v.y == 0) g.y = -ringOver;
            else if (v.y == 90 - 1) g.y = 1.0 + ringOver;
        }
        return g;
    }
    return vec2(fineAxis(v.x, u_gridN.x, ringOver, u_gridT.x, u_depthRect.y, u_halfPx.x),
                fineAxis(v.y, u_gridN.y, ringOver, u_gridT.y, u_depthRect.z, u_halfPx.y));
}
)"

// The grid: each vertex (gl_VertexID: column i, row j; v 0 at the picture's bottom) reads its eye's depth texel,
// makes the point in the drawn eye's space as (tanX, tanY, -1, 1 / distance) and takes it through u_clip. The
// colour is sampled where the vertex was in the picture (both eyes side by side in u_color; clamped half a texel
// inside the eye's half, so the other eye never bleeds in).
const char* kVs = R"(#version 300 es
precision highp float;
precision highp int;
uniform mat4 u_clip;        // the eye's clip space now from the drawn eye's space (column-major)
uniform vec4 u_tan;         // the drawn frustum's tangents: left, right, down, up
uniform vec4 u_depthRect;   // the eye's first depth column, its width and height (texels), 1 / AURORA_XR_DEPTH_REF
uniform float u_eye;        // 0 left, 1 right
uniform float u_halfTexel;  // half a colour texel of the eye's width, in [0, 1] of the eye
uniform highp sampler2D u_depth;
uniform highp sampler2D u_color;
// the window (its frames with the mask: the window mode's, a special scene's): its plane in the drawn eye's space,
// n . x = c (n toward the player), as the frame was drawn; u_window 0: not such a frame
uniform int u_window;
uniform vec4 u_winPlane;    // n, c
uniform int u_refine;       // > 0: the cells around a depth edge marked for the fragment shader's refinement
const int kGridX = 160;  // as wq_reproj.cpp's kGridX, kGridY (the fixed grid)
const int kGridY = 90;
// the grid reaches kOver past the picture on every side (its first and last rows and columns), the edge's depth and
// colour stretched out there, so a moved eye sees no empty strip at the picture's border
const float kOver = 0.02;
)" WQR_GRID_GLSL R"(
out vec2 v_uv;
out vec2 v_g;  // the vertex's place in its eye's picture (0..1, v 0 at the bottom): the refinement's first guess
// the cell this vertex closes (its lower left: the grid's indices make it the provoking vertex of both its
// triangles) has a depth edge: refined there only
flat out int v_refineCell;
float fetchInv(vec2 gc) {  // 1 / distance at gc of this eye, as Aurora drew it (0: nothing drawn)
    ivec2 q = ivec2(int(u_depthRect.x) + clamp(int(gc.x * u_depthRect.y), 0, int(u_depthRect.y) - 1),
                    clamp(int((1.0 - gc.y) * u_depthRect.z), 0, int(u_depthRect.z) - 1));
    vec4 t = texelFetch(u_depth, q, 0);
    return (floor(t.r * 255.0 + 0.5) * 256.0 + floor(t.g * 255.0 + 0.5)) / 65535.0 * u_depthRect.w;
}
void main() {
    int i = gl_VertexID % u_gridN.x;
    int j = gl_VertexID / u_gridN.x;
    vec2 g = gridG(ivec2(i, j), kOver, false);
    vec2 gc = clamp(g, 0.0, 1.0);
    vec3 dir = vec3(mix(u_tan.x, u_tan.y, g.x), mix(u_tan.z, u_tan.w, g.y), -1.0);
    // 1 / distance (metres); 0: nothing drawn, infinitely far (a direction: only turned)
    float inv = fetchInv(gc);
    v_uv = vec2((u_eye + clamp(g.x, u_halfTexel, 1.0 - u_halfTexel)) * 0.5, gc.y);
    if (u_window != 0) {
        // outside the window's mask (alpha 0) behind or on its plane (the world behind the window's frame,
        // hidden; not the pop-out's faded front, which is in front of it): its depth is the far world's, whose
        // parallax would drag the window's edge along. Taken on the plane instead (where the eye sees the frame):
        // 1 / distance = n . (tanX, tanY, -1) / c
        if (textureLod(u_color, v_uv, 0.0).a < 0.5 && dot(u_winPlane.xyz, dir) - u_winPlane.w * inv <= 0.0)
            inv = max(dot(u_winPlane.xyz, dir) / u_winPlane.w, 0.0);
    }
    // the refinement's cells: 4 x 4 depth samples over the cell this vertex closes (to its lower left); an edge
    // when 1 / distance jumps both by 0.07 / m and by 5% of the nearest (raw depth: the window's plane rule is
    // left out here, it only marks a few more cells at the frame)
    v_refineCell = 0;
    if (u_refine > 0 && i > 0 && j > 0) {
        // the cell's size (the fixed grid's, even; the fine grid's from its lower left vertex)
        vec2 cell = u_gridFine == 0 ? vec2(1.0 / float(kGridX - 1), 1.0 / float(kGridY - 1)) * (1.0 + 2.0 * kOver)
                                    : g - gridG(ivec2(i - 1, j - 1), kOver, false);
        float lo = 1e30, hi = 0.0;
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++) {
                float s = fetchInv(clamp(g - cell * (vec2(float(x), float(y)) + 0.5) / 4.0, 0.0, 1.0));
                lo = min(lo, s);
                hi = max(hi, s);
            }
        if (hi - lo > 0.07 && hi - lo > 0.05 * hi) v_refineCell = 1;
    }
    gl_Position = u_clip * vec4(dir, inv);
    v_g = gc;
}
)";
// The refinement (reprojection_refine): the grid's colour uv is only a first guess, wrong inside the cells that
// cross a depth edge (a near mast over the far sea: the edge followed the grid's cells, ~9 px steps). Per
// fragment, the line of sight of this pixel of the eye now, in the drawn eye's space: P(t) = A + t B (A the eye
// now, B its direction through the pixel: u_rayM * (gl_FragCoord.xy, 1)). A few fixed-point steps from the guess:
//   inv = 1 / distance at uv (the depth texel there; 0: infinitely far)
//   the point of the line at that distance along the drawn eye's axis (-z = distance): t = (-1 / inv - A.z) / B.z,
//   whose tangents are  tan = A.xy * inv + B.xy * s,  s = t * inv = (-1 - A.z * inv) / B.z
//   (inv 0: tan = B.xy / -B.z, the direction alone), and its uv in the drawn frustum.
// A step with no solution (s <= 0: the point behind the eye now) keeps the last uv. The edge then lands at the
// depth's resolution (2 px) instead of the grid's.
// Edges have no single fixed point: where the near hides the far there are two consistent ones (the iteration
// keeps the one nearest its guess, maybe the far: the near edge "eaten"), and in the hole the moved eye uncovers
// none (it swings between near and far: stripes, or the near twice). So, deterministically: the nearest and the
// farthest inverse depth met (the guess's included) are kept; after the steps, one step from the nearest, taken
// when consistent (the depth where it lands is about that one: the near wins); else, when the steps did not
// converge (the last move over 1.5 depth texels), one step from the farthest (the hole filled with the
// background); else the steps' end. Only in the cells the vertex shader marked (a depth edge in them).
// reprojection_refine 2 paints the pixels that did not converge magenta; 3 shows the depth over the colour.
const char* kFs = R"(#version 300 es
precision highp float;  // (mediump: the right eye's u, 0.5..1, loses about a texel on Adreno)
precision highp int;
uniform highp sampler2D u_color;
uniform highp sampler2D u_depth;
uniform vec4 u_tan;         // as the vertex shader's
uniform vec4 u_depthRect;
uniform float u_eye;
uniform float u_halfTexel;
uniform int u_refine;       // 0: the grid's uv as it is; 1: refined; 2: refined, the unconverged in magenta;
                            // 3: refined, the depth shown over the colour (grey, near light), to check they match
uniform vec3 u_rayA;        // the eye now, in the drawn eye's space
uniform mat3 u_rayM;        // (gl_FragCoord.xy, 1) -> the pixel's direction in the drawn eye's space
// the window: its plane as drawn (as the vertex shader's), and as the eye sees it now: what is behind the plane
// shows only through its rectangle (the mask, done again for this eye, so the frame's edge stays on the frame):
// the pixel's line of sight in the window's space is O + t D, D = u_winM * (gl_FragCoord.xy, 1); its crossing of
// the plane z 0 within u_winHalf
uniform int u_window;
uniform vec4 u_winPlane;
uniform vec3 u_winO;
uniform mat3 u_winM;
uniform vec2 u_winHalf;
in vec2 v_uv;
in vec2 v_g;
flat in int v_refineCell;
out vec4 o_color;
vec3 tanDir(vec2 g) { return vec3(mix(u_tan.x, u_tan.y, g.x), mix(u_tan.z, u_tan.w, g.y), -1.0); }
vec2 colorUv(vec2 g) { return vec2((u_eye + clamp(g.x, u_halfTexel, 1.0 - u_halfTexel)) * 0.5, g.y); }
// 1 / distance at g of this eye (0: nothing drawn), with alpha the colour's there: in a window's frame, outside its
// mask and not in front of its plane, the plane's (as the vertex shader takes it)
float sceneInv(vec2 g, float alpha) {
    ivec2 px = ivec2(int(u_depthRect.x) + clamp(int(g.x * u_depthRect.y), 0, int(u_depthRect.y) - 1),
                     clamp(int((1.0 - g.y) * u_depthRect.z), 0, int(u_depthRect.z) - 1));
    vec4 t = texelFetch(u_depth, px, 0);
    float inv = (floor(t.r * 255.0 + 0.5) * 256.0 + floor(t.g * 255.0 + 0.5)) / 65535.0 * u_depthRect.w;
    if (u_window != 0 && alpha < 0.5) {
        vec3 dir = tanDir(g);
        if (dot(u_winPlane.xyz, dir) - u_winPlane.w * inv <= 0.0) inv = max(dot(u_winPlane.xyz, dir) / u_winPlane.w, 0.0);
    }
    return inv;
}
float invDepth(vec2 g) {
    return sceneInv(g, u_window != 0 ? textureLod(u_color, colorUv(g), 0.0).a : 1.0);
}
// one step: the uv where the line of sight is at inverse depth inv (ok false: no such point in front of the eye)
vec2 stepFrom(float inv, vec3 b, vec2 g, out bool ok) {
    float s = (-1.0 - u_rayA.z * inv) / b.z;
    ok = s > 0.0;
    if (!ok) return g;
    vec2 tn = u_rayA.xy * inv + b.xy * s;
    return clamp((tn - u_tan.xz) / (u_tan.yw - u_tan.xz), 0.0, 1.0);
}
void main() {
    vec2 uv = v_uv;
    bool unconverged = false;
    vec2 g = v_g;
    if (u_refine > 0 && v_refineCell != 0) {
        vec3 b = u_rayM * vec3(gl_FragCoord.xy, 1.0);
        if (b.z < -1e-6) {
            vec2 prev = g;
            float invMin = 1e30, invMax = -1.0;
            bool ok = true;
            for (int k = 0; k < 3; k++) {
                float inv = invDepth(g);
                invMin = min(invMin, inv);
                invMax = max(invMax, inv);
                vec2 n = stepFrom(inv, b, g, ok);
                if (!ok) break;
                prev = g;
                g = n;
            }
            vec2 texel = 1.0 / u_depthRect.yz;
            bool converged = all(lessThanEqual(abs(g - prev), 1.5 * texel));
            unconverged = !converged;
            // the nearest met, when consistent where it lands
            vec2 gn = stepFrom(invMax, b, g, ok);
            if (ok && abs(invDepth(gn) - invMax) < 0.1 * invMax + 0.002) {
                g = gn;
            } else if (!converged) {
                // the hole: the farthest met (the background)
                vec2 gf = stepFrom(invMin, b, g, ok);
                if (ok) g = gf;
            }
        }
        uv = colorUv(g);
    }
    o_color = texture(u_color, uv);  // as the screen's swapchain has it (premultiplied by its alpha)
    if (u_window != 0) {
        // in front of the plane (what comes out of the window) or behind it, by this pixel's own depth where its
        // colour was taken
        float inv = sceneInv(g, o_color.a);
        if (dot(u_winPlane.xyz, tanDir(g)) - u_winPlane.w * inv <= 0.0) {
            vec3 d = u_winM * vec3(gl_FragCoord.xy, 1.0);
            float t = -u_winO.z / d.z;
            vec2 q = u_winO.xy + t * d.xy;
            if (!(t > 0.0) || abs(q.x) > u_winHalf.x || abs(q.y) > u_winHalf.y) o_color = vec4(0.0);
        }
    }
    if (u_refine == 2 && unconverged) o_color = vec4(1.0, 0.0, 1.0, 1.0);
    if (u_refine == 3 && o_color.a > 0.0) {
        // the depth where the colour was taken, over it (premultiplied, its alpha kept): a misplaced depth shows as
        // a grey shape off its object
        float gray = clamp(sqrt(invDepth(g) * 0.5), 0.0, 1.0);
        o_color.rgb = mix(o_color.rgb, vec3(gray) * o_color.a, 0.6);
    }
}
)";

// ---- the depth edges in two layers (reprojection_edges, with reprojection_refine 0) --------------------------
// The grid alone (kVs) has one depth per vertex: a cell across a depth edge (a near mast over the far sea) is a
// sheet from the near to the far, stretched as the eye moves (the near's border dragged over the background). With
// the edges on, the same grid is drawn twice, over a pass that finds the edges:
//  - the cells (kCellFs, once per captured frame: the depth and the eyes it was drawn for change only then): 5 x 5
//    depth texels over each grid cell, corners included (the window's plane rule as the vertex's), their nearest
//    and farthest 1 / distance and the farthest texel. A cell is an edge when its depth is not one plane: 1 /
//    distance of a plane is affine on the picture, so the corners' bilinear mix predicts every sample of a plane
//    exactly (a slanted floor, the sea at a grazing angle: not edges; the depth's 16 bits are 0.0003 / m); an edge
//    when a sample is off that by over 0.07 / m and over 5% (grass, foliage over its ground: a few % at most).
//  - the near layer (u_pass 0): a vertex touching an edge cell, on the far side of those cells' depth range (below
//    the middle of nearest and farthest), takes their nearest 1 / distance (the near moves rigidly, its own
//    vertices keep their depth); in the triangles with such a vertex, a fragment whose colour texel is behind (in
//    an edge cell: on the cell's far side and clearly behind its nearest; next to one: clearly behind the
//    triangle's depth) is dropped. Its colour uv is always the grid's own, as kVs's.
//  - the far layer (u_pass 1): a vertex touching an edge cell, on the near side, takes the farthest 1 / distance of
//    those cells and the farthest texel's colour. A fragment the near layer drops (the same test, on the same
//    interpolated values) takes its colour from the grid's own uv, exactly as kVs / kFs; only one the near layer
//    keeps (seen in the far layer: the hole the moved eye uncovers) takes the far uv, and if that texel is still
//    clearly nearer than the layer, the background of the triangle's moved vertices, then the cell's farthest
//    texel: the background alone stretched over the hole.
// Not moving (the eye where it was drawn), every vertex lands on its own pixel whatever its depth (and the clip w
// is 1 for all: the interpolation does not depend on it), so each pixel is the near layer's (the grid's colour,
// as kFs) or, where that dropped it, the far layer's with the same uv: the picture of kVs / kFs, pixel for pixel.
// The grid's vertices are kVs's (kOver 0.02) but its outer ring, pushed out to kOverEdge (lifting the head shows
// past the picture's border; that ring is outside the picture when not moving).
// The near layer is drawn in the depth range 0..0.5 and the far layer in 0.5..1, so the near layer always wins
// where it is (no equal depths to break) and the far layer shows only where the near one has nothing. Drawn near
// first: the far layer (no discard) has its hidden fragments rejected by the depth test before they are shaded.
// Each layer keeps the window's plane rule and its mask.
// reprojection_edges 2 tints the near layer's edge cells cyan and the far layer where it shows (touched) magenta.
const char* kCellVs = R"(#version 300 es
// a triangle over the viewport (gl_VertexID 0, 1, 2)
void main() {
    gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1), float((gl_VertexID & 2) * 2 - 1), 0.0, 1.0);
}
)";
const char* kCellFs = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D u_depth;
uniform highp sampler2D u_color;
uniform vec4 u_tan;         // as kVs's
uniform vec4 u_depthRect;
uniform float u_eye;
uniform float u_halfTexel;
uniform int u_window;
uniform vec4 u_winPlane;
const float kOverEdge = 0.05;  // as kEdgeVs's
)" WQR_GRID_GLSL R"(
// the cell (column ci, row cj of this eye's (u_gridN.x - 1) x (u_gridN.y - 1); its lower left vertex (ci, cj)): its
// nearest and farthest 1 / distance (as float bits), its farthest texel (x | y << 16, in the eye's depth half) and
// whether it is an edge
layout(location = 0) out uvec4 o_cell;
float sampleInv(ivec2 p) {  // 1 / distance at texel p of this eye, the window's plane rule as kVs's
    vec4 t = texelFetch(u_depth, ivec2(int(u_depthRect.x) + p.x, p.y), 0);
    float inv = (floor(t.r * 255.0 + 0.5) * 256.0 + floor(t.g * 255.0 + 0.5)) / 65535.0 * u_depthRect.w;
    if (u_window != 0) {
        vec2 gt = vec2((float(p.x) + 0.5) / u_depthRect.y, 1.0 - (float(p.y) + 0.5) / u_depthRect.z);
        vec2 uv = vec2((u_eye + clamp(gt.x, u_halfTexel, 1.0 - u_halfTexel)) * 0.5, gt.y);
        vec3 dir = vec3(mix(u_tan.x, u_tan.y, gt.x), mix(u_tan.z, u_tan.w, gt.y), -1.0);
        if (textureLod(u_color, uv, 0.0).a < 0.5 && dot(u_winPlane.xyz, dir) - u_winPlane.w * inv <= 0.0)
            inv = max(dot(u_winPlane.xyz, dir) / u_winPlane.w, 0.0);
    }
    return inv;
}
bool clearly(float a, float b) { return a - b > 0.07 && a - b > 0.05 * a; }  // a clearly over b
void main() {
    ivec2 c = ivec2(gl_FragCoord.xy) - ivec2(int(u_eye) * (u_gridN.x - 1), 0);
    vec2 g0 = clamp(gridG(c, kOverEdge, true), 0.0, 1.0);
    vec2 g1 = clamp(gridG(c + 1, kOverEdge, true), 0.0, 1.0);
    ivec2 last = ivec2(int(u_depthRect.y) - 1, int(u_depthRect.z) - 1);
    // the texels the cell's corner vertices read (kEdgeVs's fetchInv), row 0 the picture's top
    ivec2 a = clamp(ivec2(int(g0.x * u_depthRect.y), int((1.0 - g1.y) * u_depthRect.z)), ivec2(0), last);
    ivec2 b = clamp(ivec2(int(g1.x * u_depthRect.y), int((1.0 - g0.y) * u_depthRect.z)), ivec2(0), last);
    // the samples: 5 x 5 spread over the cell (the fixed grid's, as 2.1); the fine grid's cells are a few texels
    // (its step, 3): every texel of the cell, corners included, up to 5 a side (n + 1 a side, n the spans' steps)
    ivec2 n = u_gridFine == 0 ? ivec2(4) : clamp(b - a, ivec2(0), ivec2(4));
    ivec2 nd = max(n, ivec2(1));
    float s[25];
    float lo = 1e30, hi = 0.0;
    ivec2 far = a;
    for (int ky = 0; ky < 5; ky++) {
        if (ky > n.y) break;
        for (int kx = 0; kx < 5; kx++) {
            if (kx > n.x) break;
            ivec2 p = a + (ivec2(kx, ky) * (b - a)) / nd;
            float inv = sampleInv(p);
            s[ky * 5 + kx] = inv;
            if (inv < lo) {
                lo = inv;
                far = p;
            }
            hi = max(hi, inv);
        }
    }
    uint edge = 0u;
    if (clearly(hi, lo)) {
        // not one plane: a sample off the corners' bilinear mix (at its own place between them). The thresholds are
        // in 1 / distance, not per texel: a plane is predicted exactly whatever the cell's size, and a jump of the
        // depth is one in a small cell as in a large one (the fine grid's cells only have less curvature in them)
        vec2 span = vec2(max(b - a, ivec2(1)));
        float c00 = s[0], c10 = s[n.x], c01 = s[n.y * 5], c11 = s[n.y * 5 + n.x];
        for (int ky = 0; ky < 5; ky++) {
            if (ky > n.y) break;
            for (int kx = 0; kx < 5; kx++) {
                if (kx > n.x) break;
                vec2 f = vec2((ivec2(kx, ky) * (b - a)) / nd) / span;
                float p = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
                float v = s[ky * 5 + kx];
                float d = abs(v - p);
                if (d > 0.07 && d > 0.05 * max(v, p)) edge = 1u;
            }
        }
    }
    o_cell = uvec4(floatBitsToUint(lo), floatBitsToUint(hi), uint(far.x) | (uint(far.y) << 16), edge);
}
)";
// The grid of both layers: kVs's (its outer ring at kOverEdge), the vertices touching an edge cell moved to their
// cells' nearest (u_pass 0, from their far side) or farthest (u_pass 1, from their near side) depth.
const char* kEdgeVs = R"(#version 300 es
precision highp float;
precision highp int;
uniform mat4 u_clip;        // as kVs's
uniform vec4 u_tan;
uniform vec4 u_depthRect;
uniform float u_eye;
uniform float u_halfTexel;
uniform highp sampler2D u_depth;
uniform highp sampler2D u_color;
uniform highp usampler2D u_cells;  // kCellFs's: both eyes' cells side by side
uniform int u_window;
uniform vec4 u_winPlane;
uniform int u_pass;         // 0 the near layer, 1 the far layer
const float kOverEdge = 0.05;  // the vertices where kVs has them, but the outer ring, pushed out to here
)" WQR_GRID_GLSL R"(
out vec2 v_uv;      // as kVs's: the grid's own colour uv
out vec2 v_g;       // as kVs's
out float v_invN;   // the near layer's 1 / distance
out float v_invF;   // the far layer's
out vec2 v_uvF;     // the far layer's colour uv (the farthest texel's, for a vertex on its cells' near side)
out vec2 v_gF;      // and its place in the picture
out float v_bg;     // 1: the vertex touches an edge cell; 0: as kVs's in both layers
out vec2 v_bgG;     // v_gF * v_bg (v_bgG / v_bg: the touching vertices' far places, interpolated)
// the cell this vertex closes (its lower left: the provoking vertex, as kVs's): its nearest 1 / distance when an
// edge (else -1), its farthest, and where its farthest texel is
flat out vec4 v_cell;
float fetchInv(vec2 gc) {
    ivec2 q = ivec2(int(u_depthRect.x) + clamp(int(gc.x * u_depthRect.y), 0, int(u_depthRect.y) - 1),
                    clamp(int((1.0 - gc.y) * u_depthRect.z), 0, int(u_depthRect.z) - 1));
    vec4 t = texelFetch(u_depth, q, 0);
    return (floor(t.r * 255.0 + 0.5) * 256.0 + floor(t.g * 255.0 + 0.5)) / 65535.0 * u_depthRect.w;
}
vec2 colorUv(vec2 g) { return vec2((u_eye + clamp(g.x, u_halfTexel, 1.0 - u_halfTexel)) * 0.5, g.y); }
vec2 texelG(uint t) {
    return vec2((float(t & 0xffffu) + 0.5) / u_depthRect.y, 1.0 - (float(t >> 16) + 0.5) / u_depthRect.z);
}
void main() {
    ivec2 v = ivec2(gl_VertexID % u_gridN.x, gl_VertexID / u_gridN.x);
    vec2 g = gridG(v, kOverEdge, true);
    vec2 gc = clamp(g, 0.0, 1.0);
    vec3 dir = vec3(mix(u_tan.x, u_tan.y, g.x), mix(u_tan.z, u_tan.w, g.y), -1.0);
    float inv = fetchInv(gc);
    v_uv = vec2((u_eye + clamp(g.x, u_halfTexel, 1.0 - u_halfTexel)) * 0.5, gc.y);
    if (u_window != 0) {
        if (textureLod(u_color, v_uv, 0.0).a < 0.5 && dot(u_winPlane.xyz, dir) - u_winPlane.w * inv <= 0.0)
            inv = max(dot(u_winPlane.xyz, dir) / u_winPlane.w, 0.0);
    }
    // the edge cells among the four around the vertex (at the grid's border, the nearest ones)
    float lo = 1e30, hi = 0.0;
    vec2 farG = gc;
    bool touch = false;
    int col0 = int(u_eye) * (u_gridN.x - 1);
    for (int k = 0; k < 4; k++) {
        ivec2 c = ivec2(clamp(v.x - 1 + (k & 1), 0, u_gridN.x - 2), clamp(v.y - 1 + (k >> 1), 0, u_gridN.y - 2));
        uvec4 s = texelFetch(u_cells, ivec2(col0 + c.x, c.y), 0);
        float clo = uintBitsToFloat(s.x), chi = uintBitsToFloat(s.y);
        bool ce = s.w != 0u;
        if (k == 0) v_cell = vec4(ce ? chi : -1.0, clo, texelG(s.z));
        if (ce) {
            touch = true;
            if (clo < lo) {
                lo = clo;
                farG = texelG(s.z);
            }
            hi = max(hi, chi);
        }
    }
    v_g = gc;
    v_invN = inv;
    v_invF = inv;
    v_uvF = v_uv;
    v_gF = gc;
    if (touch) {
        if (inv < 0.5 * (lo + hi)) {
            v_invN = max(inv, hi);  // the far side: moved with the near
        } else {
            v_invF = min(inv, lo);  // the near side: the background behind it
            v_gF = farG;
            v_uvF = colorUv(farG);
        }
    }
    v_bg = touch ? 1.0 : 0.0;
    v_bgG = v_gF * v_bg;
    gl_Position = u_clip * vec4(dir, u_pass == 0 ? v_invN : v_invF);
}
)";
const char* kEdgeFs = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D u_color;
uniform highp sampler2D u_depth;
uniform vec4 u_tan;         // as kFs's
uniform vec4 u_depthRect;
uniform float u_eye;
uniform float u_halfTexel;
uniform int u_pass;         // 0 the near layer, 1 the far layer
uniform int u_edges;        // 2: the near layer's edge cells cyan, the far layer where it shows magenta
uniform int u_window;       // the window, as kFs's
uniform vec4 u_winPlane;
uniform vec3 u_winO;
uniform mat3 u_winM;
uniform vec2 u_winHalf;
in vec2 v_uv;
in vec2 v_g;
in float v_invN;
in float v_invF;
in vec2 v_uvF;
in vec2 v_gF;
in float v_bg;
in vec2 v_bgG;
flat in vec4 v_cell;
out vec4 o_color;
vec3 tanDir(vec2 g) { return vec3(mix(u_tan.x, u_tan.y, g.x), mix(u_tan.z, u_tan.w, g.y), -1.0); }
vec2 colorUv(vec2 g) { return vec2((u_eye + clamp(g.x, u_halfTexel, 1.0 - u_halfTexel)) * 0.5, g.y); }
float sceneInv(vec2 g, float alpha) {  // as kFs's
    ivec2 px = ivec2(int(u_depthRect.x) + clamp(int(g.x * u_depthRect.y), 0, int(u_depthRect.y) - 1),
                     clamp(int((1.0 - g.y) * u_depthRect.z), 0, int(u_depthRect.z) - 1));
    vec4 t = texelFetch(u_depth, px, 0);
    float inv = (floor(t.r * 255.0 + 0.5) * 256.0 + floor(t.g * 255.0 + 0.5)) / 65535.0 * u_depthRect.w;
    if (u_window != 0 && alpha < 0.5) {
        vec3 dir = tanDir(g);
        if (dot(u_winPlane.xyz, dir) - u_winPlane.w * inv <= 0.0) inv = max(dot(u_winPlane.xyz, dir) / u_winPlane.w, 0.0);
    }
    return inv;
}
bool clearly(float a, float b) { return a - b > 0.07 && a - b > 0.05 * a; }  // a clearly over b (nearer)
// the near layer drops the fragment whose colour texel (1 / distance t) is the background behind it: in an edge
// cell, on the cell's far side and clearly behind its nearest; next to one, clearly behind the triangle
bool dropped(float t) {
    if (v_cell.x >= 0.0) return t < 0.5 * (v_cell.x + v_cell.y) && clearly(v_cell.x, t);
    return clearly(v_invN, t);
}
void main() {
    vec2 g = v_g;
    o_color = texture(u_color, v_uv);  // as kFs's: the grid's own uv
    bool touched = v_bg > 0.0;  // a vertex of this triangle touches an edge cell
    if (touched) {
        bool drop = dropped(sceneInv(g, o_color.a));
        if (u_pass == 0) {
            if (drop) discard;
        } else if (!drop) {
            // the far layer where the near layer keeps its fragment: seen only in the hole the moved eye uncovers
            // (the near gone from here); the background instead of the near smeared over it
            g = v_gF;
            o_color = textureLod(u_color, v_uvF, 0.0);
            if (clearly(sceneInv(g, o_color.a), v_invF)) {
                g = v_bgG / v_bg;
                o_color = textureLod(u_color, colorUv(g), 0.0);
                if (clearly(sceneInv(g, o_color.a), v_invF)) {
                    g = v_cell.zw;
                    o_color = textureLod(u_color, colorUv(g), 0.0);
                }
            }
        }
    }
    if (u_window != 0) {
        // the window's mask done again for this pixel (as kFs's)
        float inv = sceneInv(g, o_color.a);
        if (dot(u_winPlane.xyz, tanDir(g)) - u_winPlane.w * inv <= 0.0) {
            vec3 d = u_winM * vec3(gl_FragCoord.xy, 1.0);
            float t = -u_winO.z / d.z;
            vec2 q = u_winO.xy + t * d.xy;
            if (!(t > 0.0) || abs(q.x) > u_winHalf.x || abs(q.y) > u_winHalf.y) o_color = vec4(0.0);
        }
    }
    if (u_edges == 2 && o_color.a > 0.0) {
        if (u_pass == 0 && v_cell.x >= 0.0) o_color.rgb = mix(o_color.rgb, vec3(0.0, 1.0, 1.0) * o_color.a, 0.35);
        else if (u_pass == 1 && touched) o_color.rgb = mix(o_color.rgb, vec3(1.0, 0.0, 1.0) * o_color.a, 0.35);
    }
}
)";

// ---- the fine edges (reprojection_edge_mode 1, with reprojection_edges) -------------------------------------
// The edges' near layer alone (kEdgeVs, u_pass 0: the vertices touching an edge cell on its far side moved with
// the near, so the near's whole cells move rigidly and its outline is always inside them; the next ring of cells
// stretched over the hole the moved eye uncovers: one sheet, no gap), drawn once, and in its triangles that touch
// an edge cell no colour from the grid at all: each pixel's own, found along its line of sight in the depth (the
// refinement's search, kFs's), so the edge lands at the depth's resolution instead of the cells'. Elsewhere (a
// plane: nothing to find) the grid's uv, as kEdgeFs's. No discard and no second layer: cheaper than the two layers.
// The search, per pixel: the line of sight of this pixel of the eye now in the drawn eye's space, P(t) = A + t B;
// from the grid's guess, three fixed-point steps (the depth where the guess is, then the point of the line at that
// depth, kFs's stepFrom), the nearest and farthest 1 / distance met kept; then, deterministically:
//  - one step from the nearest, taken when consistent (the depth where it lands is about that one): what is in
//    front wins (the near over the background it moved onto);
//  - else, converged (the last move under 1.5 depth texels): the steps' end;
//  - else (the steps swing between the near and the far: the hole the moved eye uncovers, or the near's side seen
//    past it) one step from the farthest, taken when consistent (the background really seen there);
//  - else the hole proper: the farthest's step lands on the near that hid that background when the frame was
//    drawn (kFs takes it anyway: the near's border repeated in the hole, the "double"); instead the boundary
//    between the nearest's step (on the background beside the near) and the farthest's (on the near) is found by
//    halving it, and the background one depth texel past it is taken: the background next to the near stretched
//    over the hole, as the two layers' far layer does, never a copy of the near.
// Not moving (the eye where it was drawn), the line of sight starts at the drawn eye (A 0): every step lands on the
// pixel's own place whatever the depth, so the search ends there at once (converged; the nearest's step is that
// same place): each pixel takes its own colour, as the two layers' (kEdgeFs) do.
// The window's plane rule and its mask, as kEdgeFs's. reprojection_edges 2 tints the searched pixels cyan and the
// filled holes magenta.
const char* kFineFs = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D u_color;
uniform highp sampler2D u_depth;
uniform vec4 u_tan;         // as kFs's
uniform vec4 u_depthRect;
uniform float u_eye;
uniform float u_halfTexel;
uniform int u_edges;        // 2: the searched pixels cyan, the filled holes magenta
uniform vec3 u_rayA;        // as kFs's: the eye now, in the drawn eye's space
uniform mat3 u_rayM;        // (gl_FragCoord.xy, 1) -> the pixel's direction in the drawn eye's space
uniform int u_window;       // the window, as kFs's
uniform vec4 u_winPlane;
uniform vec3 u_winO;
uniform mat3 u_winM;
uniform vec2 u_winHalf;
in vec2 v_uv;
in vec2 v_g;
in float v_bg;
out vec4 o_color;
vec3 tanDir(vec2 g) { return vec3(mix(u_tan.x, u_tan.y, g.x), mix(u_tan.z, u_tan.w, g.y), -1.0); }
vec2 colorUv(vec2 g) { return vec2((u_eye + clamp(g.x, u_halfTexel, 1.0 - u_halfTexel)) * 0.5, g.y); }
float sceneInv(vec2 g, float alpha) {  // as kFs's
    ivec2 px = ivec2(int(u_depthRect.x) + clamp(int(g.x * u_depthRect.y), 0, int(u_depthRect.y) - 1),
                     clamp(int((1.0 - g.y) * u_depthRect.z), 0, int(u_depthRect.z) - 1));
    vec4 t = texelFetch(u_depth, px, 0);
    float inv = (floor(t.r * 255.0 + 0.5) * 256.0 + floor(t.g * 255.0 + 0.5)) / 65535.0 * u_depthRect.w;
    if (u_window != 0 && alpha < 0.5) {
        vec3 dir = tanDir(g);
        if (dot(u_winPlane.xyz, dir) - u_winPlane.w * inv <= 0.0) inv = max(dot(u_winPlane.xyz, dir) / u_winPlane.w, 0.0);
    }
    return inv;
}
float invDepth(vec2 g) {
    return sceneInv(g, u_window != 0 ? textureLod(u_color, colorUv(g), 0.0).a : 1.0);
}
// one step (kFs's): the place where the line of sight is at inverse depth inv (ok false: not in front of the eye)
vec2 stepFrom(float inv, vec3 b, vec2 g, out bool ok) {
    float s = (-1.0 - u_rayA.z * inv) / b.z;
    ok = s > 0.0;
    if (!ok) return g;
    vec2 tn = u_rayA.xy * inv + b.xy * s;
    return clamp((tn - u_tan.xz) / (u_tan.yw - u_tan.xz), 0.0, 1.0);
}
bool consistent(vec2 p, float inv) { return abs(invDepth(p) - inv) < 0.1 * inv + 0.002; }  // (kFs's test)
void main() {
    vec2 g = v_g;
    vec2 uv = v_uv;
    int found = 0;  // 1: searched; 2: a hole filled with the background beside it
    if (v_bg > 0.0) {
        vec3 b = u_rayM * vec3(gl_FragCoord.xy, 1.0);
        if (b.z < -1e-6) {
            found = 1;
            vec2 prev = g;
            float invMin = 1e30, invMax = -1.0;
            bool ok = true;
            for (int k = 0; k < 3; k++) {
                float inv = invDepth(g);
                invMin = min(invMin, inv);
                invMax = max(invMax, inv);
                vec2 n = stepFrom(inv, b, g, ok);
                if (!ok) break;
                prev = g;
                g = n;
            }
            vec2 texel = 1.0 / u_depthRect.yz;
            bool converged = all(lessThanEqual(abs(g - prev), 1.5 * texel));
            bool okN, okF;
            vec2 gn = stepFrom(invMax, b, g, okN);
            if (okN && consistent(gn, invMax)) {
                g = gn;  // the nearest met, where it really is
            } else if (!converged) {
                vec2 gf = stepFrom(invMin, b, g, okF);
                if (okF && consistent(gf, invMin)) {
                    g = gf;  // the background, seen
                } else if (okF && okN && invDepth(gn) <= 0.5 * (invMin + invMax)) {
                    // the hole: the boundary between gn (the background beside the near) and gf (on the near),
                    // its background side, then a depth texel further into the background (not the near's rim)
                    float mid = 0.5 * (invMin + invMax);
                    vec2 lo = gn, hi = gf;
                    for (int k = 0; k < 4; k++) {
                        vec2 m = 0.5 * (lo + hi);
                        if (invDepth(m) <= mid) lo = m;
                        else hi = m;
                    }
                    vec2 away = (gn - gf) * u_depthRect.yz;  // toward the background, in depth texels
                    float len = length(away);
                    vec2 past = lo + (len > 1e-6 ? away / len * texel : vec2(0.0));
                    g = len > 1e-6 && invDepth(past) <= mid ? past : lo;
                    found = 2;
                } else if (okF) {
                    g = gf;
                }
            }
            uv = colorUv(g);
        }
    }
    o_color = texture(u_color, uv);  // as the screen's swapchain has it (premultiplied by its alpha)
    if (u_window != 0) {
        // the window's mask done again for this pixel (as kFs's), by the depth where its colour was taken
        float inv = sceneInv(g, o_color.a);
        if (dot(u_winPlane.xyz, tanDir(g)) - u_winPlane.w * inv <= 0.0) {
            vec3 d = u_winM * vec3(gl_FragCoord.xy, 1.0);
            float t = -u_winO.z / d.z;
            vec2 q = u_winO.xy + t * d.xy;
            if (!(t > 0.0) || abs(q.x) > u_winHalf.x || abs(q.y) > u_winHalf.y) o_color = vec4(0.0);
        }
    }
    if (u_edges == 2 && o_color.a > 0.0) {
        if (found == 1) o_color.rgb = mix(o_color.rgb, vec3(0.0, 1.0, 1.0) * o_color.a, 0.35);
        else if (found == 2) o_color.rgb = mix(o_color.rgb, vec3(1.0, 0.0, 1.0) * o_color.a, 0.35);
    }
}
)";

// a program from its two shaders (0: it did not link, logged as `what`)
GLuint link(const char* vs, const char* fs, const char* what) {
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
        char log[1024] = "";
        glGetProgramInfoLog(prog, sizeof log, nullptr, log);
        rlog("%s did not link: %s", what, log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

GridShape gridShape(GLuint prog) {
    GridShape s;
    s.n = glGetUniformLocation(prog, "u_gridN");
    s.fine = glGetUniformLocation(prog, "u_gridFine");
    s.t = glGetUniformLocation(prog, "u_gridT");
    s.halfPx = glGetUniformLocation(prog, "u_halfPx");
    return s;
}

// the grid's uniforms (g.grid's), into the program in use
void setGridShape(const GridShape& s);

// a grid program's samplers (colour 0, depth 1) and uniforms; it is left in use
GridLocs gridLocs(GLuint prog) {
    GridLocs l;
    glUseProgram(prog);
    l.shape = gridShape(prog);
    glUniform1i(glGetUniformLocation(prog, "u_color"), 0);
    glUniform1i(glGetUniformLocation(prog, "u_depth"), 1);
    l.clip = glGetUniformLocation(prog, "u_clip");
    l.tan = glGetUniformLocation(prog, "u_tan");
    l.depthRect = glGetUniformLocation(prog, "u_depthRect");
    l.eye = glGetUniformLocation(prog, "u_eye");
    l.halfTexel = glGetUniformLocation(prog, "u_halfTexel");
    l.refine = glGetUniformLocation(prog, "u_refine");
    l.window = glGetUniformLocation(prog, "u_window");
    l.winPlane = glGetUniformLocation(prog, "u_winPlane");
    l.winO = glGetUniformLocation(prog, "u_winO");
    l.winM = glGetUniformLocation(prog, "u_winM");
    l.winHalf = glGetUniformLocation(prog, "u_winHalf");
    l.rayA = glGetUniformLocation(prog, "u_rayA");
    l.rayM = glGetUniformLocation(prog, "u_rayM");
    return l;
}

bool initProgram() {
    g.prog = link(kVs, kFs, "program");
    if (!g.prog) return false;
    g.base = gridLocs(g.prog);
    // the grid's triangles: made for its size by ensureGrid (the vertices have no attributes: gl_VertexID)
    glGenVertexArrays(1, &g.vao);
    glGenBuffers(1, &g.ibo);
    g.grid = GridDims{};
    if (g.timer) glGenQueries(kQueries, g.queries);
    return true;
}

// The grid for an eye's depth of dw x dh texels (reprojection_grid: g.gridMode)
GridDims gridFor(int dw, int dh) {
    GridDims d;
    if (g.gridMode == 0 || dw < 1 || dh < 1) {
        d.nx = kGridX;
        d.ny = kGridY;
        return d;
    }
    d.fine = true;
    d.step = std::max(kFineStep, (std::max(dw, dh) + kFineSpan - 1) / kFineSpan);
    d.step = std::max(d.step, int(std::ceil(std::sqrt(double(dw) * double(dh) / double(kFineVerts)))));
    // the inner vertices on the texel centres t0, t0 + step, ... up to the last texel, the leftover split on
    // both sides
    d.t0x = ((dw - 1) % d.step) / 2;
    d.t0y = ((dh - 1) % d.step) / 2;
    // + the outer ring and the first and last pixel centres, each side
    d.nx = (dw - 1 - d.t0x) / d.step + 1 + 4;
    d.ny = (dh - 1 - d.t0y) / d.step + 1 + 4;
    return d;
}

// The index buffer for grid d (when it is not the one there): two triangles per cell, 16-bit indices while they
// fit (the fixed grid's, as 2.1), else 32-bit. Both triangles end on the cell's upper right: GLES's provoking
// vertex (the last) is then the same for both, the vertex whose flat v_refineCell / v_cell describes this cell
// (its lower left).
void ensureGrid(const GridDims& d) {
    if (d == g.grid) return;
    const size_t cells = size_t(d.nx - 1) * size_t(d.ny - 1);
    const bool wide = size_t(d.nx) * size_t(d.ny) > 65536;
    glBindVertexArray(g.vao);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g.ibo);
    if (!wide) {
        std::vector<uint16_t> idx;
        idx.reserve(cells * 6);
        for (int j = 0; j + 1 < d.ny; j++)
            for (int i = 0; i + 1 < d.nx; i++) {
                const uint16_t a = uint16_t(j * d.nx + i), b = uint16_t(a + 1), c = uint16_t(a + d.nx), e = uint16_t(c + 1);
                idx.insert(idx.end(), {a, b, e, c, a, e});
            }
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx.size() * sizeof(uint16_t)), idx.data(), GL_STATIC_DRAW);
        g.indexType = GL_UNSIGNED_SHORT;
    } else {
        std::vector<uint32_t> idx;
        idx.reserve(cells * 6);
        for (int j = 0; j + 1 < d.ny; j++)
            for (int i = 0; i + 1 < d.nx; i++) {
                const uint32_t a = uint32_t(j * d.nx + i), b = a + 1, c = a + uint32_t(d.nx), e = c + 1;
                idx.insert(idx.end(), {a, b, e, c, a, e});
            }
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx.size() * sizeof(uint32_t)), idx.data(), GL_STATIC_DRAW);
        g.indexType = GL_UNSIGNED_INT;
    }
    glBindVertexArray(0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    g.indexCount = GLsizei(cells * 6);
    g.grid = d;
    g.cellsDirty = true;  // the edges' cells are the grid's
    if (d.fine)
        rlog("grid: fine, %d x %d vertices an eye (a vertex every %d depth texels, on their centres; depth %u x %u an "
             "eye), %zu triangles an eye, %s indices",
             d.nx, d.ny, d.step, g.depthW / 2, g.depthH, cells * 2, wide ? "32-bit" : "16-bit");
    else
        rlog("grid: fixed, %d x %d vertices an eye (as 2.1), %zu triangles an eye", d.nx, d.ny, cells * 2);
}

void setGridShape(const GridShape& s) {
    glUniform2i(s.n, g.grid.nx, g.grid.ny);
    glUniform1i(s.fine, g.grid.fine ? 1 : 0);
    glUniform3i(s.t, g.grid.t0x, g.grid.t0y, std::max(g.grid.step, 1));
    glUniform2f(s.halfPx, 0.5f / float(g.eyeW), 0.5f / float(g.eyeH));
}

void dropEdges() {
    if (g.cellsFbo) glDeleteFramebuffers(1, &g.cellsFbo);
    if (g.cellsTex) glDeleteTextures(1, &g.cellsTex);
    if (g.progEdge) glDeleteProgram(g.progEdge);
    if (g.progCells) glDeleteProgram(g.progCells);
    if (g.progFine) glDeleteProgram(g.progFine);
    g.cellsFbo = g.cellsTex = g.progEdge = g.progCells = g.progFine = 0;
    g.cellsW = g.cellsH = 0;
    if (g.timer && g.cellQueries[0]) glDeleteQueries(kQueries, g.cellQueries);
    for (GLuint& q : g.cellQueries) q = 0;
    for (bool& b : g.cellQueryBusy) b = false;
    g.cellsDirty = true;
}

GLuint makeTexture(GLenum format, uint32_t w, uint32_t h, GLint filter);

// The two layers' programs and the cells' target (reprojection_edges), made the first time they are drawn (after
// initProgram: its grid's indices and vertex array are theirs too). False: the grid alone from then on (logged).
bool initEdges() {
    g.progCells = link(kCellVs, kCellFs, "the edges' cells program");
    g.progEdge = g.progCells ? link(kEdgeVs, kEdgeFs, "the edges' program") : 0;
    if (!g.progCells || !g.progEdge) {
        dropEdges();
        g.edgeFailed = true;
        rlog("the edges cannot be drawn: the grid alone");
        return false;
    }
    glUseProgram(g.progCells);
    glUniform1i(glGetUniformLocation(g.progCells, "u_color"), 0);
    glUniform1i(glGetUniformLocation(g.progCells, "u_depth"), 1);
    g.uCellTan = glGetUniformLocation(g.progCells, "u_tan");
    g.uCellDepthRect = glGetUniformLocation(g.progCells, "u_depthRect");
    g.uCellEye = glGetUniformLocation(g.progCells, "u_eye");
    g.uCellHalfTexel = glGetUniformLocation(g.progCells, "u_halfTexel");
    g.uCellWindow = glGetUniformLocation(g.progCells, "u_window");
    g.uCellWinPlane = glGetUniformLocation(g.progCells, "u_winPlane");
    g.cellShape = gridShape(g.progCells);
    g.edge = gridLocs(g.progEdge);
    glUniform1i(glGetUniformLocation(g.progEdge, "u_cells"), 2);
    g.uPass = glGetUniformLocation(g.progEdge, "u_pass");
    g.uEdges = glGetUniformLocation(g.progEdge, "u_edges");
    // the cells' target: made for the grid's size by ensureCells
    glGenFramebuffers(1, &g.cellsFbo);
    if (g.timer) glGenQueries(kQueries, g.cellQueries);
    g.cellsDirty = true;
    rlog("the edges' programs made");
    return true;
}

// The fine edges' program (reprojection_edge_mode 1), made the first time it is drawn (after initEdges: the cells
// are theirs). False: the two layers from then on (logged).
bool initFine() {
    g.progFine = link(kEdgeVs, kFineFs, "the fine edges' program");
    if (!g.progFine) {
        g.fineFailed = true;
        rlog("the fine edges cannot be drawn: the two layers instead");
        return false;
    }
    g.fine = gridLocs(g.progFine);
    glUniform1i(glGetUniformLocation(g.progFine, "u_cells"), 2);
    glUniform1i(glGetUniformLocation(g.progFine, "u_pass"), 0);  // kEdgeVs's near layer, always
    g.uFineEdges = glGetUniformLocation(g.progFine, "u_edges");
    rlog("the fine edges' program made");
    return true;
}

// The cells' target for the grid's size (g.grid): both eyes' (nx - 1) x (ny - 1) side by side; 1 / distance as
// float bits (RGBA32UI is colour-renderable in GLES 3.0, a float target is not). False: the grid alone from then on.
bool ensureCells() {
    const int w = 2 * (g.grid.nx - 1), h = g.grid.ny - 1;
    if (g.cellsTex && w == g.cellsW && h == g.cellsH) return true;
    if (g.cellsTex) glDeleteTextures(1, &g.cellsTex);
    g.cellsTex = makeTexture(GL_RGBA32UI, uint32_t(w), uint32_t(h), GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, g.cellsFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.cellsTex, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        rlog("the edges' cells (%d x %d) are not a complete framebuffer (0x%x): the grid alone", w, h, status);
        dropEdges();
        g.edgeFailed = true;
        return false;
    }
    g.cellsW = w;
    g.cellsH = h;
    g.cellsDirty = true;
    return true;
}

void dropImports() {
    for (Imported& im : g.imports) {
        if (im.fbo) glDeleteFramebuffers(1, &im.fbo);
        if (im.texture) glDeleteTextures(1, &im.texture);
        if (im.image != EGL_NO_IMAGE_KHR) g.egl.destroyImage(g.egl.display, im.image);
        AHardwareBuffer_release(im.buffer);
    }
    g.imports.clear();
}

void dropSwapchain() {
    g.lastValid = false;  // (2.5: its image gone)
    g.lastShown = false;
    if (g.chain != XR_NULL_HANDLE) xrDestroySwapchain(g.chain);
    g.chain = XR_NULL_HANDLE;
    g.images.clear();
    g.outW = g.outH = 0;
}

// Everything but the EGL calls: reprojection off (or failed)
void freeAll() {
    dropImports();
    dropSwapchain();
    dropEdges();
    GLuint fbos[] = {g.colorFbo, g.depthFbo, g.outFbo};
    for (GLuint f : fbos)
        if (f) glDeleteFramebuffers(1, &f);
    GLuint texs[] = {g.colorTex, g.depthTex};
    for (GLuint t : texs)
        if (t) glDeleteTextures(1, &t);
    if (g.depthRb) glDeleteRenderbuffers(1, &g.depthRb);
    if (g.ibo) glDeleteBuffers(1, &g.ibo);
    if (g.vao) glDeleteVertexArrays(1, &g.vao);
    if (g.prog) glDeleteProgram(g.prog);
    if (g.timer && g.queries[0]) glDeleteQueries(kQueries, g.queries);
    for (GLuint& q : g.queries) q = 0;
    for (bool& b : g.queryBusy) b = false;
    g.colorFbo = g.depthFbo = g.outFbo = g.colorTex = g.depthTex = g.depthRb = g.ibo = g.vao = g.prog = 0;
    g.grid = GridDims{};
    g.indexCount = 0;
    g.eyeW = g.eyeH = g.depthW = g.depthH = 0;
    g.valid = g.pendingColor = g.pendingDepth = false;
}

// Something of this cannot be made: Aurora stops drawing the depth and all of it is freed; off until reprojection
// is turned off and on again (configure)
void fail(const char* why) {
    rlog("%s: off until turned off and on again", why);
    aurora_xr_set_eye_depth(false);
    freeAll();
    g.failed = true;
}

GLuint makeTexture(GLenum format, uint32_t w, uint32_t h, GLint filter) {
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexStorage2D(GL_TEXTURE_2D, 1, format, GLsizei(w), GLsizei(h));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

const Imported* importDepth(AHardwareBuffer* buffer) {
    for (const Imported& im : g.imports)
        if (im.buffer == buffer) return &im;
    Imported im;
    im.buffer = buffer;
    AHardwareBuffer_acquire(buffer);
    EGLClientBuffer client = g.egl.nativeClientBuffer(buffer);
    const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    im.image = client ? g.egl.createImage(g.egl.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, attr)
                      : EGL_NO_IMAGE_KHR;
    if (im.image == EGL_NO_IMAGE_KHR) {
        if (g.importFails++ % 600 == 0)
            rlog("eglCreateImageKHR for a depth buffer failed (0x%x; %u times)", eglGetError(), g.importFails);
        AHardwareBuffer_release(buffer);
        return nullptr;
    }
    glGenTextures(1, &im.texture);
    glBindTexture(GL_TEXTURE_2D, im.texture);
    g.egl.imageTargetTexture(GL_TEXTURE_2D, (GLeglImageOES)im.image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &im.fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, im.fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im.texture, 0);
    const GLenum status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        if (g.importFails++ % 600 == 0)
            rlog("a depth buffer cannot be read as a framebuffer (0x%x; %u times)", status, g.importFails);
        glDeleteFramebuffers(1, &im.fbo);
        glDeleteTextures(1, &im.texture);
        g.egl.destroyImage(g.egl.display, im.image);
        AHardwareBuffer_release(buffer);
        return nullptr;
    }
    while (g.imports.size() >= 6) {  // Aurora's three slots, and three more after a size change
        Imported& old = g.imports.front();
        glDeleteFramebuffers(1, &old.fbo);
        glDeleteTextures(1, &old.texture);
        g.egl.destroyImage(g.egl.display, old.image);
        AHardwareBuffer_release(old.buffer);
        g.imports.erase(g.imports.begin());
    }
    g.imports.push_back(im);
    rlog("imported Aurora depth buffer %p as texture %u", (void*)buffer, im.texture);
    return &g.imports.back();
}

bool ensureOutput(XrSession session, uint32_t w, uint32_t h, bool srgb) {
    if (g.chain != XR_NULL_HANDLE && w == g.outW && h == g.outH && srgb == g.outSrgb) return true;
    dropSwapchain();
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.format = srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    sc.sampleCount = 1;
    sc.width = w;
    sc.height = h;
    sc.faceCount = 1;
    sc.arraySize = 1;
    sc.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(session, &sc, &g.chain))) {
        rlog("xrCreateSwapchain %ux%u failed: off", w, h);
        g.chain = XR_NULL_HANDLE;
        return false;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(g.chain, 0, &n, nullptr);
    g.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(g.chain, n, &n, (XrSwapchainImageBaseHeader*)g.images.data());
    if (!g.outFbo) glGenFramebuffers(1, &g.outFbo);
    if (g.depthRb) glDeleteRenderbuffers(1, &g.depthRb);
    glGenRenderbuffers(1, &g.depthRb);
    glBindRenderbuffer(GL_RENDERBUFFER, g.depthRb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, GLsizei(w), GLsizei(h));
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    g.outW = w;
    g.outH = h;
    g.outSrgb = srgb;
    rlog("swapchain %ux%u (both eyes), %u images", w, h, n);
    return true;
}

// the timer queries done: their times added (the grid's, `queries`; the edges' cells', `cellQueries`)
void pollQueries() {
    if (!g.timer) return;
    auto poll = [](GLuint* queries, bool* busy, uint64_t& total, uint32_t& samples) {
        for (int k = 0; k < kQueries; k++) {
            if (!busy[k]) continue;
            GLuint avail = 0;
            glGetQueryObjectuiv(queries[k], GL_QUERY_RESULT_AVAILABLE, &avail);
            if (!avail) continue;
            GLint disjoint = 0;
            glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
            GLuint ns = 0;
            glGetQueryObjectuiv(queries[k], GL_QUERY_RESULT, &ns);
            busy[k] = false;
            if (!disjoint) {
                total += ns;
                samples++;
            }
        }
    };
    poll(g.queries, g.queryBusy, g.gpuNs, g.gpuSamples);
    if (g.cellQueries[0]) poll(g.cellQueries, g.cellQueryBusy, g.cellGpuNs, g.cellGpuSamples);
}

void maybeLog() {
    const uint64_t now = nowNs();
    if (g.logAt == 0) g.logAt = now;
    if (now - g.logAt < kLogEveryNs) return;
    const double secs = double(now - g.logAt) / 1e9;
    g.logAt = now;
    // edges: as drawn (0 while refine is on or the edges' programs failed); their mode, as drawn too
    const int edges = g.refine == 0 && !g.edgeFailed ? g.edges : 0;
    const bool fine = edges > 0 && g.edgeMode == 1 && !g.fineFailed;
    char gridText[96];
    snprintf(gridText, sizeof gridText, "%s grid %dx%d, edge mode %s", g.grid.fine ? "fine" : "fixed", g.grid.nx,
             g.grid.ny, edges == 0 ? "-" : fine ? "1 fine edges" : "0 cut (2.2)");
    if (g.gpuSamples > 0) {
        const double grid = double(g.gpuNs) / 1e6 / g.gpuSamples;
        rlog("mode %d (refine %d, edges %d, %s), %u headset frames reprojected in %.1f s (%u of them the last pass "
             "again; %u not: no depth for the frame shown), %u Aurora frames captured; GPU %.2f ms a pass, CPU %.2f ms",
             g.mode, g.refine, edges, gridText, g.drawn + g.reused, secs, g.reused, g.fallbacks, g.captures, grid,
             g.drawn ? double(g.cpuNs) / 1e6 / g.drawn : 0.0);
        // the edges' cells, once per captured frame: their time each, and spread over the headset frames
        if (edges > 0 && g.cellGpuSamples > 0 && g.drawn > 0) {
            const double cells = double(g.cellGpuNs) / 1e6 / g.cellGpuSamples;
            const double perFrame = cells * g.cellRuns / g.drawn;
            rlog("edges (%s): GPU %.2f ms %s, %.2f ms the cells (%u times: %.2f ms a headset frame); "
                 "%.2f ms a headset frame in all",
                 fine ? "fine" : "cut", grid, fine ? "the grid with the fine edges" : "the near and far layers", cells,
                 g.cellRuns, perFrame, grid + perFrame);
        }
    } else {
        rlog("mode %d (refine %d, edges %d, %s), %u headset frames reprojected in %.1f s (%u not: no depth for the "
             "frame shown; %u the last pass again), %u Aurora frames captured; CPU %.2f ms a pass (no GPU timer)",
             g.mode, g.refine, edges, gridText, g.drawn + g.reused, secs, g.fallbacks, g.reused, g.captures,
             g.drawn ? double(g.cpuNs) / 1e6 / g.drawn : 0.0);
    }
    g.gpuNs = g.cpuNs = g.cellGpuNs = 0;
    g.gpuSamples = g.drawn = g.fallbacks = g.captures = g.cellGpuSamples = g.cellRuns = g.reused = 0;
}

}  // namespace

void init(const Egl& egl) {
    g.egl = egl;
    const char* exts = (const char*)glGetString(GL_EXTENSIONS);
    g.timer = exts != nullptr && strstr(exts, "GL_EXT_disjoint_timer_query") != nullptr;
    g.ready = egl.createImage && egl.destroyImage && egl.nativeClientBuffer && egl.imageTargetTexture;
}

int mode() { return g.mode; }

bool lastPass(XrCompositionLayerProjectionView views[2]) {
    if (!g.lastShown || g.chain == XR_NULL_HANDLE || g.lastViews[0].subImage.swapchain != g.chain) return false;
    views[0] = g.lastViews[0];
    views[1] = g.lastViews[1];
    g.lastPassShown++;
    return true;
}

void configure(XrSession session, int m, int refine, int edges, int grid, int edgeMode) {
    (void)session;
    grid = std::clamp(grid, 0, 1);
    if (grid != g.gridMode) {
        g.gridMode = grid;  // (the index buffer follows at the next pass: ensureGrid)
        g.lastValid = false;  // (2.5: the last pass drawn otherwise)
        if (m > 0)
            rlog("grid %s", grid == 0 ? "fixed (160 x 90, as 2.1)" : "fine (on the depth's texel centres)");
    }
    refine = std::clamp(refine, 0, 3);
    if (refine != g.refine) {
        g.refine = refine;
        g.lastValid = false;  // (2.5: the last pass drawn otherwise)
        if (m > 0)
            rlog("refinement %s", refine == 0 ? "off (the grid's uv)"
                                  : refine == 1 ? "on"
                                  : refine == 2 ? "on, the pixels that did not converge in magenta"
                                                : "on, the depth shown over the colour");
    }
    edges = std::clamp(edges, 0, 2);
    if (edges != g.edges) {
        g.edges = edges;
        g.lastValid = false;  // (2.5: the last pass drawn otherwise)
        if (m > 0)
            rlog("edges %s%s", edges == 0 ? "off (the grid alone)"
                               : edges == 1 ? "on (near and far layers)"
                                            : "on, tinted (the near layer's edge cells cyan, the far layer magenta)",
                 edges > 0 && g.refine > 0 ? " (not while the refinement is on)" : "");
    }
    edgeMode = std::clamp(edgeMode, 0, 1);
    if (edgeMode != g.edgeMode) {
        g.edgeMode = edgeMode;
        g.lastValid = false;  // (2.5: the last pass drawn otherwise)
        if (m > 0)
            rlog("edge mode %s", edgeMode == 0 ? "0 (cut: the near and far layers, as 2.2)"
                                               : "1 (fine edges: each edge pixel along its line of sight)");
    }
    m = std::clamp(m, 0, 2);
    if (m == g.mode) return;
    const bool wasOn = g.mode > 0;
    g.mode = m;
    g.lastValid = false;  // (2.5: the last pass drawn otherwise)
    if (m > 0 && !g.ready) {
        rlog("no EGL image support: stays off");
        g.mode = 0;
        return;
    }
    if ((m > 0) != wasOn) {
        aurora_xr_set_eye_depth(m > 0);
        if (m == 0) freeAll();
        g.failed = false;
        g.edgeFailed = false;
        g.fineFailed = false;
        g.logAt = 0;
        g.gpuNs = g.cpuNs = 0;
        g.gpuSamples = g.drawn = g.fallbacks = g.captures = 0;
    }
    rlog("%s", m == 0 ? "off" : m == 1 ? "on (the eyes' position now; their orientation and frustum as drawn)"
                                       : "on (the eyes' pose and frustum now)");
}

bool beginColor(uint32_t bufferW, uint32_t height, uint32_t eyeW, bool srgb) {
    g.pendingColor = false;
    if (g.mode == 0 || g.failed || eyeW == 0 || height == 0 || bufferW < 2 * eyeW) return false;
    GLint maxDims[2] = {0, 0};
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, maxDims);
    if (GLint(bufferW) > maxDims[0] || GLint(height) > maxDims[1]) return false;
    if (!g.colorTex || g.eyeW != eyeW || g.eyeH != height || g.colorSrgb != srgb) {
        if (g.colorTex) glDeleteTextures(1, &g.colorTex);
        g.colorTex = makeTexture(srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8, 2 * eyeW, height, GL_LINEAR);
        if (!g.colorFbo) glGenFramebuffers(1, &g.colorFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, g.colorFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.colorTex, 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        g.eyeW = eyeW;
        g.eyeH = height;
        g.colorSrgb = srgb;
        rlog("the eyes' copy: %ux%u (%s)", 2 * eyeW, height, srgb ? "sRGB" : "RGBA8");
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            rlog("the eyes' copy is not a complete framebuffer (0x%x)", status);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            fail("the eyes' copy");
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g.colorFbo);
    // the whole buffer's width: the copy's full-screen triangle lands each buffer texel on one of ours, the
    // eyes in the first 2 * eyeW columns (the rest falls outside and is not drawn)
    glViewport(0, 0, GLsizei(bufferW), GLsizei(height));
    g.pendingColor = true;
    return true;
}

void captureDepth(AHardwareBuffer* depth, uint32_t width, uint32_t height) {
    g.pendingDepth = false;
    if (g.mode == 0 || g.failed || depth == nullptr || width < 2 || height == 0) return;
    const Imported* im = importDepth(depth);
    if (im == nullptr) return;
    if (!g.depthTex || g.depthW != width || g.depthH != height) {
        if (g.depthTex) glDeleteTextures(1, &g.depthTex);
        g.depthTex = makeTexture(GL_RGBA8, width, height, GL_NEAREST);
        if (!g.depthFbo) glGenFramebuffers(1, &g.depthFbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g.depthFbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.depthTex, 0);
        const GLenum status = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        g.depthW = width;
        g.depthH = height;
        rlog("the eyes' depth: %ux%u", width, height);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            rlog("the eyes' depth is not a complete framebuffer (0x%x)", status);
            fail("the eyes' depth");
            return;
        }
    }
    // texel for texel, rows as they are (row 0 the picture's top, as Aurora wrote them)
    glBindFramebuffer(GL_READ_FRAMEBUFFER, im->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g.depthFbo);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, GLint(width), GLint(height), 0, 0, GLint(width), GLint(height), GL_COLOR_BUFFER_BIT,
                      GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    g.pendingDepth = true;
}

void commit(bool captured, uint32_t tag, const XrPosef drawn[2], const XrFovf& drawnFov, const XrPosef* window,
            float windowHalfW, float windowHalfH) {
    g.valid = captured && drawn != nullptr && g.pendingColor && g.pendingDepth;
    g.tag = tag;
    if (g.valid) {
        g.capPose[0] = drawn[0];
        g.capPose[1] = drawn[1];
        g.capFov = drawnFov;
        g.capWindow = window != nullptr;
        if (window != nullptr) {
            g.capWindowPose = *window;
            g.capWindowHalf[0] = windowHalfW;
            g.capWindowHalf[1] = windowHalfH;
        }
    }
    g.pendingColor = g.pendingDepth = false;
    g.captureSerial++;  // (any commit: what the last pass showed is no longer this frame's)
    if (g.valid) {
        g.captures++;
        g.cellsDirty = true;  // the edges' cells are this capture's depth, eyes and window
    }
}

bool render(XrSession session, XrSpace space, XrTime time, uint32_t tag, bool srgb, const XrPosef* window,
            float windowHalfW, float windowHalfH, XrCompositionLayerProjectionView views[2]) {
    if (g.mode == 0 || g.failed) return false;
    maybeLog();
    if (!g.valid || g.tag != tag || !g.colorTex || !g.depthTex) {
        g.fallbacks++;
        return false;
    }
    // the eyes now
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView now[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(session, &li, &vs, 2, &n, now)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        g.fallbacks++;
        return false;
    }
    if (!g.prog && !initProgram()) {
        fail("the program");
        return false;
    }
    // the grid for this capture's depth (its size follows the resolution, dynres's steps included)
    ensureGrid(gridFor(int(g.depthW / 2), int(g.depthH)));
    // the depth edges in two layers (reprojection_edges; not with the refinement, which keeps the grid alone)
    const bool edges = g.edges > 0 && g.refine == 0 && !g.edgeFailed && (g.progEdge || initEdges()) && ensureCells();
    // the fine edges (reprojection_edge_mode 1) over the same cells instead of the two layers; with 0 nothing of
    // theirs is made nor drawn
    const bool fine = edges && g.edgeMode == 1 && !g.fineFailed && (g.progFine || initFine());
    if (!ensureOutput(session, 2 * g.eyeW, g.eyeH, srgb)) {
        fail("the swapchain");
        return false;
    }
    // 2.5: the last pass again (kReuseM): the same capture, grid, programs and output, the window where it was, and
    // both eyes within kReuseM of the positions it was drawn for. Its views as they were: the swapchain still holds
    // its image (the last one released)
    if (g.mode == 1 && g.lastValid && g.lastCapture == g.captureSerial && !g.cellsDirty &&
        g.lastViews[0].subImage.swapchain == g.chain && g.lastViews[0].subImage.imageRect.extent.width == int32_t(g.eyeW) &&
        g.lastViews[0].subImage.imageRect.extent.height == int32_t(g.eyeH) && g.lastHasWindow == (window != nullptr)) {
        auto near = [](const XrVector3f& a, const XrVector3f& b, float d) {
            const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
            return x * x + y * y + z * z <= d * d;
        };
        bool same = near(now[0].pose.position, g.lastEyePos[0], kReuseM) && near(now[1].pose.position, g.lastEyePos[1], kReuseM);
        if (same && window != nullptr) {
            const XrPosef& a = *window;
            const XrPosef& b = g.lastWindow;
            same = near(a.position, b.position, 1e-5f) && std::fabs(a.orientation.x - b.orientation.x) < 1e-6f &&
                   std::fabs(a.orientation.y - b.orientation.y) < 1e-6f &&
                   std::fabs(a.orientation.z - b.orientation.z) < 1e-6f &&
                   std::fabs(a.orientation.w - b.orientation.w) < 1e-6f;
        }
        if (same) {
            views[0] = g.lastViews[0];
            views[1] = g.lastViews[1];
            g.reused++;
            return true;
        }
    }
    g.lastValid = false;  // (set again once this pass is drawn)
    const XrPosef* drawn = g.capPose;
    const XrFovf drawnFov = g.capFov;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g.chain, &acq, &idx))) return false;
    if (XR_FAILED(xrWaitSwapchainImage(g.chain, &wait))) {
        XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(g.chain, &rel);
        g.lastShown = false;  // (an image released undrawn: the last one no longer the last pass)
        return false;
    }
    const uint64_t cpuStart = nowNs();  // (after the wait for the compositor's image)
    pollQueries();
    const float tl = std::tan(drawnFov.angleLeft), tr = std::tan(drawnFov.angleRight);
    const float td = std::tan(drawnFov.angleDown), tu = std::tan(drawnFov.angleUp);
    const uint32_t dEyeW = g.depthW / 2;
    // each eye's uniforms, worked out first (the edges' cells need both eyes' before the grid is drawn)
    struct EyeUniforms {
        XrPosef outPose;
        XrFovf outFov;
        float clip[16];
        float rayM[9], rayA[3];
        float winPlane[4], winM[9], winO[3], winHalf[2];
    } eu[2];
    for (int eye = 0; eye < 2; eye++) {
        EyeUniforms& u = eu[eye];
        // where the eye is shown: mode 1, its position now with the orientation and frustum it was drawn with
        // (the compositor turns it to the eye's orientation, exactly, as it does without reprojection, and the
        // picture keeps all it has); mode 2, its pose now with the drawn frustum widened by kWiden (not the runtime's
        // whole one: the window's fitted frustum would be spread over it, blurred and mostly empty)
        XrPosef outPose = drawn[eye];
        XrFovf outFov = drawnFov;
        if (g.mode == 1) {
            outPose.position = now[eye].pose.position;
        } else {
            outPose = now[eye].pose;
            const float cx = 0.5f * (tl + tr), hx = 0.5f * (tr - tl) * kWiden;
            const float cy = 0.5f * (td + tu), hy = 0.5f * (tu - td) * kWiden;
            outFov = {std::atan(cx - hx), std::atan(cx + hx), std::atan(cy + hy), std::atan(cy - hy)};
        }
        u.outPose = outPose;
        u.outFov = outFov;
        const M4 clip = mul(mul(projection(std::tan(outFov.angleLeft), std::tan(outFov.angleRight),
                                           std::tan(outFov.angleDown), std::tan(outFov.angleUp)),
                                viewOf(outPose)),
                            fromPose(drawn[eye]));
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) u.clip[j * 4 + i] = clip.m[i][j];
        // the refinement's line of sight: the eye now in the drawn eye's space (srcFromOut = view(drawn) *
        // pose(out)): its origin A, and the pixel's direction B = R * K * (fragX, fragY, 1), K taking the pixel
        // to the output frustum's tangents (x, y, -1) in this eye's viewport
        const float ol = std::tan(outFov.angleLeft), orr = std::tan(outFov.angleRight);
        const float od = std::tan(outFov.angleDown), ou = std::tan(outFov.angleUp);
        const float kx = (orr - ol) / float(g.eyeW), ky = (ou - od) / float(g.eyeH);
        const float x0 = float(eye * g.eyeW);
        // K (row-major): (kx, 0, ol - x0 kx), (0, ky, od), (0, 0, -1)
        const float K[3][3] = {{kx, 0.0f, ol - x0 * kx}, {0.0f, ky, od}, {0.0f, 0.0f, -1.0f}};
        // R (the rotation of a rigid map from the eye now) * K, column-major for GLSL
        auto rayMatrix = [&](const M4& m, float* out) {
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 3; c++) {
                    float v = 0.0f;
                    for (int k = 0; k < 3; k++) v += m.m[r][k] * K[k][c];
                    out[c * 3 + r] = v;
                }
        };
        if (g.refine > 0 || fine) {
            const M4 so = mul(viewOf(drawn[eye]), fromPose(outPose));
            rayMatrix(so, u.rayM);
            u.rayA[0] = so.m[0][3];
            u.rayA[1] = so.m[1][3];
            u.rayA[2] = so.m[2][3];
        }
        // the window (a frame drawn with its mask): its plane in the drawn eye's space as the frame had it, for the
        // texels outside its mask, and the eye now in the window's space where it stands now (`window`, else as
        // drawn) for the mask done again per pixel
        if (g.capWindow) {
            const M4 ws = mul(viewOf(drawn[eye]), fromPose(g.capWindowPose));  // the drawn eye's from the window's
            const float n[3] = {ws.m[0][2], ws.m[1][2], ws.m[2][2]};  // its +z (toward the player)
            const float c = n[0] * ws.m[0][3] + n[1] * ws.m[1][3] + n[2] * ws.m[2][3];
            u.winPlane[0] = n[0];
            u.winPlane[1] = n[1];
            u.winPlane[2] = n[2];
            u.winPlane[3] = c;
            const bool now = window != nullptr;
            const M4 wo = mul(viewOf(now ? *window : g.capWindowPose), fromPose(outPose));  // the window's from now
            rayMatrix(wo, u.winM);
            u.winO[0] = wo.m[0][3];
            u.winO[1] = wo.m[1][3];
            u.winO[2] = wo.m[2][3];
            u.winHalf[0] = now ? windowHalfW : g.capWindowHalf[0];
            u.winHalf[1] = now ? windowHalfH : g.capWindowHalf[1];
        }
    }
    if (edges && g.cellsDirty) {
        // the edges' cells, both eyes, once per captured frame (they depend only on its depth, its eyes' frustum
        // and poses, and its window: all kept with the capture); their own target, before the swapchain's (no
        // switching back), timed apart
        g.cellsDirty = false;
        g.cellRuns++;
        int cellQuery = -1;
        if (g.timer && g.cellQueries[0] && !g.cellQueryBusy[g.cellQueryNext]) {
            cellQuery = g.cellQueryNext;
            g.cellQueryNext = (g.cellQueryNext + 1) % kQueries;
            glBeginQuery(GL_TIME_ELAPSED_EXT, g.cellQueries[cellQuery]);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, g.cellsFbo);
        const GLenum whole = GL_COLOR_ATTACHMENT0;  // all of it written: the last one's not loaded
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &whole);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(g.progCells);
        glBindVertexArray(g.vao);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, g.depthTex);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g.colorTex);
        glUniform4f(g.uCellTan, tl, tr, td, tu);
        glUniform1f(g.uCellHalfTexel, 0.5f / float(g.eyeW));
        glUniform1i(g.uCellWindow, g.capWindow ? 1 : 0);
        setGridShape(g.cellShape);
        for (int eye = 0; eye < 2; eye++) {
            glUniform4f(g.uCellDepthRect, float(eye * dEyeW), float(dEyeW), float(g.depthH), 1.0f / AURORA_XR_DEPTH_REF);
            glUniform1f(g.uCellEye, float(eye));
            if (g.capWindow) glUniform4fv(g.uCellWinPlane, 1, eu[eye].winPlane);
            glViewport(eye * (g.grid.nx - 1), 0, g.grid.nx - 1, g.grid.ny - 1);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        if (cellQuery >= 0) {
            glEndQuery(GL_TIME_ELAPSED_EXT);
            g.cellQueryBusy[cellQuery] = true;
        }
    }
    int query = -1;
    if (g.timer && g.queries[0] && !g.queryBusy[g.queryNext]) {
        query = g.queryNext;
        g.queryNext = (g.queryNext + 1) % kQueries;
        glBeginQuery(GL_TIME_ELAPSED_EXT, g.queries[query]);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g.outFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.images[idx].image, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g.depthRb);
    glViewport(0, 0, GLsizei(g.outW), GLsizei(g.outH));
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);  // outside the grid: nothing (transparent)
    glClearDepthf(1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(fine ? g.progFine : edges ? g.progEdge : g.prog);
    glBindVertexArray(g.vao);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, g.depthTex);
    if (edges) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, g.cellsTex);
        glUniform1i(fine ? g.uFineEdges : g.uEdges, g.edges);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g.colorTex);
    const GridLocs& L = fine ? g.fine : edges ? g.edge : g.base;
    setGridShape(L.shape);
    for (int eye = 0; eye < 2; eye++) {
        const EyeUniforms& u = eu[eye];
        glUniformMatrix4fv(L.clip, 1, GL_FALSE, u.clip);
        glUniform4f(L.tan, tl, tr, td, tu);
        glUniform4f(L.depthRect, float(eye * dEyeW), float(dEyeW), float(g.depthH), 1.0f / AURORA_XR_DEPTH_REF);
        glUniform1f(L.eye, float(eye));
        glUniform1f(L.halfTexel, 0.5f / float(g.eyeW));
        glUniform1i(L.refine, g.refine);
        if (g.refine > 0 || fine) {
            glUniformMatrix3fv(L.rayM, 1, GL_FALSE, u.rayM);
            glUniform3f(L.rayA, u.rayA[0], u.rayA[1], u.rayA[2]);
        }
        glUniform1i(L.window, g.capWindow ? 1 : 0);
        if (g.capWindow) {
            glUniform4f(L.winPlane, u.winPlane[0], u.winPlane[1], u.winPlane[2], u.winPlane[3]);
            glUniformMatrix3fv(L.winM, 1, GL_FALSE, u.winM);
            glUniform3f(L.winO, u.winO[0], u.winO[1], u.winO[2]);
            glUniform2f(L.winHalf, u.winHalf[0], u.winHalf[1]);
        }
        glViewport(GLint(eye * g.eyeW), 0, GLsizei(g.eyeW), GLsizei(g.eyeH));
        if (!edges) {
            glDrawElements(GL_TRIANGLES, g.indexCount, g.indexType, nullptr);
        } else if (fine) {
            // the near layer's sheet once, in the whole depth range (no far layer: the search fills the holes)
            glDrawElements(GL_TRIANGLES, g.indexCount, g.indexType, nullptr);
        } else {
            // the near layer in the depth range's front half, then the far layer in its back half: the near always
            // wins where it is, the far fills where it is not (its hidden fragments rejected before shading)
            glUniform1i(g.uPass, 0);
            glDepthRangef(0.0f, 0.5f);
            glDrawElements(GL_TRIANGLES, g.indexCount, g.indexType, nullptr);
            glUniform1i(g.uPass, 1);
            glDepthRangef(0.5f, 1.0f);
            glDrawElements(GL_TRIANGLES, g.indexCount, g.indexType, nullptr);
        }
        views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        views[eye].pose = u.outPose;
        views[eye].fov = u.outFov;
        views[eye].subImage.swapchain = g.chain;
        views[eye].subImage.imageRect = {{int32_t(eye * g.eyeW), 0}, {int32_t(g.eyeW), int32_t(g.eyeH)}};
    }
    if (edges) {
        glDepthRangef(0.0f, 1.0f);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
    }
    // the depth was only for the folds: not stored
    const GLenum discard = GL_DEPTH_ATTACHMENT;
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &discard);
    if (query >= 0) {
        glEndQuery(GL_TIME_ELAPSED_EXT);
        g.queryBusy[query] = true;
    }
    glBindVertexArray(0);
    glDisable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g.chain, &rel);
    g.cpuNs += nowNs() - cpuStart;
    g.drawn++;
    // 2.5 (kReuseM): this pass, to show again
    g.lastValid = true;
    g.lastShown = true;
    g.lastCapture = g.captureSerial;
    g.lastEyePos[0] = now[0].pose.position;
    g.lastEyePos[1] = now[1].pose.position;
    g.lastHasWindow = window != nullptr;
    if (window != nullptr) g.lastWindow = *window;
    g.lastViews[0] = views[0];
    g.lastViews[1] = views[1];
    return true;
}

}  // namespace wqr
