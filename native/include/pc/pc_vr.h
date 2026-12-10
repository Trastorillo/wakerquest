/*
 * pc_vr.h - the diorama in the Meta Quest (native/src/pc/game_hooks/pc_vr_diorama.cpp): the world as
 * a model on a table in the room, through Aurora's view delta (patch 0019) and the XR layer
 * (android/xr/wq_xr.cpp). Android only; elsewhere these do nothing.
 */
#ifndef PC_VR_H
#define PC_VR_H

#ifdef __cplusplus
struct view_class;
struct Vec;

/* The painter's world block (pc_fps60_view_begin/_end, m_Do_graphic.cpp): with the diorama on, the
   draws with the camera's projection are drawn for the headset's eyes. True when it is on (the 60
   fps camera interpolation then stays off). */
bool pc_vr_view_begin(view_class* view);
void pc_vr_view_end(void);
/* The sun, the stars and the sky's clouds (pc_fps60_sky_begin/_end): not in the model. */
void pc_vr_sky_begin(void);
void pc_vr_sky_end(void);

/* The game's culling (mDoLib_clipper, m_Do_lib.h) while the diorama is on: what lies on the table is
   drawn, wherever the game camera looks. 1 culled, 0 drawn; -1: the diorama is off, the camera's test
   applies. m is the game camera's view times the model's matrix, as the clipper takes it. */
/* The options menu's "Realidad virtual" page (pc_menu.cpp): one xr.ini key set (android/xr/wq_xr.h
   wq_xr_set); nothing elsewhere. */
void pc_vr_setting(const char* key, const char* value);
/* The model, the window and the giant screen back where xr.ini's defaults put them (android/xr/wq_xr.h
   wq_xr_reset_position); nothing elsewhere. */
void pc_vr_reset_position(void);
/* 1.5: the headset's session stopped without the app ending (taken off, a system dialog over it): the game
   waits while true (pc_frame.cpp); false elsewhere. Any thread. */
bool pc_vr_paused(void);
/* One xr.ini key's value in effect, as the file would hold it (into out, size bytes); false elsewhere or for a key
   the layer does not show. */
bool pc_vr_value(const char* key, char* out, int size);
/* xr.ini's Rendimiento preset (perf_preset: "ahorro", "equilibrado", "maximo", "personal"); "" elsewhere. */
const char* pc_vr_perf_preset(void);
/* The internal resolution (lines) xr.ini gives the mode in effect (the window, less as it grows; the giant
   screen in 3D; or the rest), -1 elsewhere; base: the key's own value. And its xr.ini key ("resolution"
   elsewhere). Every frame (pc_menu.cpp syncVrResolution). */
int pc_vr_resolution(int* base);
const char* pc_vr_resolution_key(void);
/* 2.5 (xr.ini eye_aspect): the shape (width / height) Aurora's buffer should have now, 0 for the window's
   (windowAspect, given). Every frame (pc_menu.cpp syncVrEyeAspect). */
float pc_vr_eye_aspect(float windowAspect);
/* The dynamic resolution in the headset (pc_vr_dynres.cpp, xr.ini dynres; off by default): the lines to
   draw with for the mode's `lines` (base: its xr.ini key's value; a change starts over at the top), fewer
   while the game's frame rate stays low. idle: frames not counted (a menu or the headset's panel open,
   settings.ini's resolution in effect). `lines` as it is when off and elsewhere. Every frame
   (pc_menu.cpp syncVrResolution). */
int pc_vr_dynres_lines(int lines, int base, bool idle);
/* The options menu, every frame (pc_menu.cpp menuFrame): for the headset's laser pointer. */
void pc_vr_menu_state(bool open, float width, float height, bool hovered);
/* The headset's settings panel (android/xr/wq_panel.cpp), every frame (pc_menu.cpp menuFrame): its game
   settings mirrored and its changes applied; returns 1 while it is open (the game waits), | 2 once
   when it asks for the game's full options menu. 0 elsewhere. */
int pc_vr_panel_frame(void);

/* The census (pc_census.cpp, COS_CENSUS): who the clips that follow are for, for the window's line of
   what passes its culling: the actor drawing (fopAc_Draw) or a kind of drawer that is no actor (the
   grass, the trees, the flowers...). Set for a scope, the previous owner put back after it. */
extern const void* pc_vr_clip_actor;
extern const char* pc_vr_clip_kind;
struct PcVrClipOwner {
    const void* prevActor;
    const char* prevKind;
    PcVrClipOwner(const void* actor, const char* kind) : prevActor(pc_vr_clip_actor), prevKind(pc_vr_clip_kind) {
        pc_vr_clip_actor = actor;
        pc_vr_clip_kind = kind;
    }
    ~PcVrClipOwner() {
        pc_vr_clip_actor = prevActor;
        pc_vr_clip_kind = prevKind;
    }
};

/* The characters' draw distance (pc_npc_distance.cpp, xr.ini npc_draw_distance): 1 when fopAc_Draw
   leaves this actor out as culled (an NPC far from Link, outside events and first-person views, with
   hysteresis), 2 when it is left out but nearer than 30 m (its execute goes on), else 0. */
int pc_npc_distance_hidden(void* actor);

/* The vegetation's adaptive draw distance (pc_veg_distance.cpp, xr.ini vegetation_*): a plant at
   (x, y, z) of this radius (game units) drawn at this scale: 1 in full, under 1 shrinking at the edge,
   0 left out (as culled). pc_veg_far_scale: the far plane's factor a packet widens the clipper by (the
   game's, or 1 while plants are cut). pc_veg_scale_mtx: a model(-view) matrix scaled about its origin.
   pc_veg_distance_saturated: 1 at vegetation_min and still overloaded, or the adaptive cut off (the
   dynamic resolution's turn up to 2.1.1; 2.2: unused, pc_vr_dynres.cpp no longer waits for it). */
float pc_veg_draw_scale(float x, float y, float z, float radius);
float pc_veg_far_scale(float gameScale);
/* A palm's (Obj_Lpalm) scale: pc_veg_draw_scale's, and its own fixed distance (xr.ini palm_draw_distance)
   always, with the same fade at the edge. */
float pc_veg_palm_scale(float x, float y, float z);
void pc_veg_scale_mtx(float (*mtx)[4], float scale);
int pc_veg_distance_saturated(void);

/* The room's ambience (mode = pantalla, xr.ini ambient; pc_vr_diorama.cpp): the game's own ambient
   actors drawn a second time outside the giant screen (Aurora patch 0034). The actor whose draws are
   taken (nullptr: none); J3DJoint::entryIn hands its packets over while fopAc_Draw draws it, and the
   painter draws them again for the room after the particles (pc_vr_ambient_draw). */
extern const void* pc_vr_ambient_actor;  /* the first of them; nullptr: none (the test's cheap check) */
int pc_vr_ambient_is(const void* actor);  /* 1 for an ambient actor this frame */
void pc_vr_ambient_record(void* matPacket, void* shapePacket);
/* While the painter draws the ambience again, JPAEmitterManager::draw draws only the emitters of this
   user id (the weather's seagulls, then its wind lines), each placed in the room its own way. */
extern int pc_vr_ambient_jpa;
int pc_vr_ambient_jpa_kept(unsigned short userId);
/* The weather's spores (the Forbidden Woods' green and blue motes, dKyr_drawHousi): their size times
   this, and no shadows on the ground, while the painter draws them again for the room (1 elsewhere). */
extern float pc_vr_housi_size;
/* The moya mist (drawCloudShadow) drawn again for the room by the painter (1.1.2): pc_vr_moya_room set
   meanwhile (0 elsewhere): its rotation not moved, its alpha times pc_vr_moya_alpha, and only the sprites
   whose world height is within pc_vr_moya_bottom..pc_vr_moya_top (under the player's head, above the
   room's floor). */
extern int pc_vr_moya_room;
extern float pc_vr_moya_alpha, pc_vr_moya_top, pc_vr_moya_bottom;
void pc_vr_ambient_draw(void);
/* The game's flowers again for the room (d_flower.cpp, 1.2.6): those it draws now, where they stand in the game
   (kind: bit 0 the second kind, bit 1 cut); and n of them drawn at these position matrices, unfogged. */
/* The immersive mode's laser (pc_vr_diorama.cpp, 1.3.4): the right hand's ray in the world (game units), for the bow
   and the boomerang, while it applies: returns 1. pc_vr_laser_hit: how far along it (game units) it met something. */
int pc_vr_laser(float* origin, float* direction);
/* 1 in the immersive mode: the bow and the boomerang aim by the hand, with no first-person camera (1.3.5). */
int pc_vr_immersive(void);
/* 2.5: aiming with the hand in the room: the immersive mode or the model (not the window, which keeps the game's
   first-person aim): the bow, the boomerang, the hookshot and the grappling hook stay in the third person, the
   camera as it was (the boomerang's way since 1.3.4), the game's own sight not drawn. */
int pc_vr_hand_aim(void);
/* 2.5: the hand's laser aims (any mode that has it): the game's own sight not drawn. */
int pc_vr_laser_aim(void);
/* 2.5 (gpu_gate): before a new game frame, the wait for the GPU while the headset waits for it (0 outside VR). */
void pc_vr_gpu_gate(void);
void pc_vr_laser_hit(float units);
struct PcVrFlower {
    const void* id;
    float x, y, z;
    unsigned char kind;
};
int pc_vr_flowers_visible(struct PcVrFlower* out, int max);
void pc_vr_flowers_draw(const float (*mtx)[3][4], const unsigned char* kinds, int n);

class J3DModel;
int pc_vr_clip_sphere(const f32 m[3][4], const Vec* center, f32 radius);
int pc_vr_clip_box(const f32 m[3][4], const Vec* max, const Vec* min);
int pc_vr_clip_model(J3DModel* model); /* the hidden joints' shapes, as clipByBox */
#endif

#endif /* PC_VR_H */
