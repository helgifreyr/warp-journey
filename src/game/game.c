// Warp journey viewer: one scripted Alcubierre trip (rest -> accelerate ->
// cruise -> decelerate -> rest) on a timeline you can play and scrub, seen
// from a camera riding inside the bubble or from stationary observers.
// All relativity lives in the fragment shader; this file is the timeline,
// cameras, scene list, HUD and screenshot/frame export.
#include "game.h"
#include "../gpu/warp_renderer.h"
#include "raylib.h"
#include "raymath.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(PLATFORM_WEB)
#include <emscripten/emscripten.h>
#endif

// Units: c = 1. Distance and time share a unit ("light-units").
#define PATH_LEN   160.0f   // departure (x = 0) to arrival (x = PATH_LEN)
#define T_DEPART   0.0f     // the bubble starts moving (exactly at rest before)
#define T_ACCEL    4.0f     // duration of the speed-up, and of the slow-down
#define T_BEFORE   8.0f     // timeline starts this long before departure
#define T_AFTER    70.0f    // ... and ends this long after arrival

// Scenes (N swaps them). The journey, cameras and physics are identical in both;
// only the bodies around the route and the sky change.
enum { SCENE_SOLAR = 0, SCENE_INTERSTELLAR = 1, SCENE_COUNT };
static const char* SCENE_NAMES[] = { "inside a star system", "between the stars" };

enum { CAM_SHIP = 0, CAM_DEPART = 1, CAM_ARRIVE = 2, CAM_CHASE = 3 };
static const char* CAM_NAMES[] = { "ship (inside the bubble)", "observer at departure",
                                   "observer at arrival, looking back along the route",
                                   "chase (outside the bubble)" };
// Observer presets. The arrival observer sits past the arrival point looking back
// toward the departure point, so the arrival and the whole route are in view.
static const Vector3 DEPART_OBS = { -7.0f, 2.5f, 10.0f };
static const Vector3 ARRIVE_OBS = { 160.0f + 12.0f, 3.0f, 7.0f };

typedef struct {
    const char* name;
    Vector3 pos;
    float radius;
    int type;              // 0 star, 1 rocky, 2 gas giant, 3 ice
    Vector3 c1, c2;
    float ringIn, ringOut;
    Vector3 axis;
} WorldBody;

static const float RENDER_SCALES[] = { 1.0f, 0.75f, 0.5f, 0.35f };

struct Game {
    WarpRenderer* rr;
    WorldBody bodies[WARP_MAX_BODIES];
    int numBodies;
    int scene;                        // SCENE_*

    // journey
    float vMax, R, sigma;
    bool pocket;                      // Van Den Broeck pocket (K)
    float alpha;                      // its expansion: inside is 1 + alpha times bigger
    float t, playRate;
    bool playing;

    // cameras
    int cam;                          // CAM_*
    float shipYaw, shipPitch, shipDist;
    float chaseYaw, chasePitch, chaseDist;
    bool chaseFrame;                  // chase cam keeps the ship's IMAGE framed (V toggles)
    Vector3 obsPos;
    float obsYaw, obsPitch;
    float fov;

    // look
    bool doppler, glow, hud, help, info, mouseCaptured;
    float exposure;
    int scaleIdx;

    float clock, helpTimer, msgTimer;
    char msg[320];
    bool shotPending;
};

// ---- journey (must match metric_alcubierre.glsl) ---------------------------------
// arrival = the moment it stops. Route length = vMax (t_arrive - T_DEPART - T_ACCEL).
static float t_arrive(const Game* g) { return T_DEPART + PATH_LEN / g->vMax + T_ACCEL; }
static float t_min(void) { return T_DEPART - T_BEFORE; }
// Long enough for light from the departure to cross the route to the arrival observer.
static float t_max(const Game* g) {
    return fmaxf(t_arrive(g) + T_AFTER, T_DEPART + Vector3Length(ARRIVE_OBS) + 15.0f);
}

// smootherstep ramp and its integral: exactly as metric_alcubierre.glsl
static double ramp_S(double u) { return u * u * u * (10.0 + u * (-15.0 + 6.0 * u)); }
static double ramp_I(double u) { return u * u * u * u * (2.5 + u * (-3.0 + u)); }
static float traj_v(const Game* g, float t) {
    double tb = t_arrive(g), td = tb - T_ACCEL;
    if (t <= T_DEPART || t >= tb) return 0.0f;
    if (t < T_DEPART + T_ACCEL) return (float)(g->vMax * ramp_S((t - T_DEPART) / T_ACCEL));
    if (t <= td) return g->vMax;
    return (float)(g->vMax * (1.0 - ramp_S((t - td) / T_ACCEL)));
}
static float traj_x(const Game* g, float t) {
    double tb = t_arrive(g), td = tb - T_ACCEL, v = g->vMax;
    if (t <= T_DEPART) return 0.0f;
    if (t >= tb) return PATH_LEN;
    if (t < T_DEPART + T_ACCEL) return (float)(v * T_ACCEL * ramp_I((t - T_DEPART) / T_ACCEL));
    if (t <= td) return (float)(v * (t - T_DEPART - T_ACCEL) + 0.5 * v * T_ACCEL);
    double w = (t - td) / T_ACCEL;
    return (float)(v * T_ACCEL * (w - ramp_I(w)) + v * (td - T_DEPART - 0.5 * T_ACCEL));
}
static const char* phase_name(const Game* g, float t) {
    float tb = t_arrive(g);
    if (t <= T_DEPART) return "waiting at departure";
    if (t < T_DEPART + T_ACCEL) return "accelerating";
    if (t <= tb - T_ACCEL) return "cruising";
    if (t < tb) return "decelerating";
    return "arrived";
}

// ---- frames -----------------------------------------------------------------------------
static Vector3 dir_from_angles(float yaw, float pitch) {
    return (Vector3){ cosf(pitch) * cosf(yaw), sinf(pitch), cosf(pitch) * sinf(yaw) };
}
static void angles_from_dir(Vector3 d, float* yaw, float* pitch) {
    *pitch = asinf(Clamp(d.y, -1.0f, 1.0f));
    *yaw = atan2f(d.z, d.x);
}

static float ship_cam_max_dist(const Game* g) {   // stay inside the flat interior
    return fmaxf(0.9f, g->R - 2.5f / g->sigma - 0.05f);
}

// ---- Van Den Broeck pocket (Class. Quantum Grav. 16 (1999) 3973) ----------------------------
// B = 1 + alpha for r < Rt, eq. 12 between, 1 beyond Rt + Dt. Like the paper, Rt = Dt,
// and the pocket sits where the Alcubierre f is 1 (Rt + Dt < R).
#define POCKET_N 80.0                 // his n in eq. 12 ("sufficiently large"; he uses 80)
static float pocket_Rt(const Game* g) { return fmaxf(0.25f, 0.5f * (g->R - 3.0f / g->sigma)); }
// alpha actually used: at least enough that the ship fits inside the pocket
static float pocket_alpha(const Game* g) {
    float k = fminf(1.0f, g->R / 1.6f);              // ship_scale() in scene.glsl
    return fmaxf(g->alpha, 0.98f * k / (0.8f * pocket_Rt(g)) - 1.0f);
}
// proper (measured) distance from the centre out to coordinate radius r: integral of B dr,
// done exactly (eq. 12 integrates to alpha Dt [w^n - (n-1)/(n+1) w^(n+1)])
static double pocket_F(double w) { return pow(w, POCKET_N) - (POCKET_N - 1) / (POCKET_N + 1) * pow(w, POCKET_N + 1); }
static double coord_to_proper(const Game* g, double r) {
    if (!g->pocket) return r;
    double a = pocket_alpha(g), Rt = pocket_Rt(g), Dt = Rt;
    if (r <= Rt) return (1 + a) * r;
    double w = r < Rt + Dt ? (Rt + Dt - r) / Dt : 0.0;
    return (1 + a) * Rt + (r - Rt) + a * Dt * (pocket_F(1.0) - pocket_F(w));
}
static double proper_to_coord(const Game* g, double s) {
    if (!g->pocket) return s;
    double a = pocket_alpha(g), Rt = pocket_Rt(g), Dt = Rt;
    if (s <= (1 + a) * Rt) return s / (1 + a);
    double sOut = coord_to_proper(g, Rt + Dt);
    if (s >= sOut) return Rt + Dt + (s - sOut);
    double lo = Rt, hi = Rt + Dt;
    for (int i = 0; i < 60; i++) { double m = 0.5 * (lo + hi); if (coord_to_proper(g, m) < s) lo = m; else hi = m; }
    return 0.5 * (lo + hi);
}
// Light inside a static, spherical pocket keeps its impact parameter b = B(r) r sin(angle
// from the radial direction). It can only cross the wall if B r >= b all the way out, so
// anything with b above the minimum of B r over the wall is trapped for good (total
// internal reflection). Returns that minimum and where it is.
static void pocket_trap(const Game* g, float* rMin, float* bMin) {
    double a = pocket_alpha(g), Rt = pocket_Rt(g), Dt = Rt, best = 1e30, at = Rt + Dt;
    for (int i = 0; i <= 4000; i++) {
        double r = Rt + Dt * i / 4000.0, w = (Rt + Dt - r) / Dt;
        double B = a * pow(w, POCKET_N - 1) * (POCKET_N - (POCKET_N - 1) * w) + 1;
        if (B * r < best) { best = B * r; at = r; }
    }
    *rMin = (float)at; *bMin = (float)best;
}

// ship camera distance is kept in PROPER units, so the ship looks the same size
static float ship_cam_max_proper(const Game* g) { return (float)coord_to_proper(g, ship_cam_max_dist(g)); }

// Chase camera: must stay outside the bubble wall (the metric there is not flat).
static float chase_min_dist(const Game* g) { return g->R + 3.0f / g->sigma + 0.6f; }

// The chase camera is a stationary observer placed relative to the ship's TRUE
// position, so it sees light that left the ship earlier: the image lags behind
// (toward a camera behind it) and looks closer. Above 1c no light gets out ahead,
// so the ship is visible only within asin(1/v) of its tail.

// Where the ship APPEARS from `cam` at time t: the latest emission time te with
// t - te = |cam - X(te)| (straight light paths; ignores the bubble's own lensing).
static bool apparent_ship(const Game* g, Vector3 cam, float t, Vector3* img) {
    float hi = t, fhi = -Vector3Distance(cam, (Vector3){ traj_x(g, t), 0, 0 });
    for (int i = 0; i < 1600; i++) {
        float lo = hi - 0.25f;
        float flo = (t - lo) - Vector3Distance(cam, (Vector3){ traj_x(g, lo), 0, 0 });
        if (flo >= 0.0f) {
            for (int k = 0; k < 30; k++) {          // bisect [lo, hi]
                float m = 0.5f * (lo + hi);
                float fm = (t - m) - Vector3Distance(cam, (Vector3){ traj_x(g, m), 0, 0 });
                if (fm >= 0.0f) lo = m; else hi = m;
            }
            *img = (Vector3){ traj_x(g, 0.5f * (lo + hi)), 0, 0 };
            return true;
        }
        hi = lo; fhi = flo;
    }
    (void)fhi;
    return false;
}

// Orbit direction actually used. With framing on, above 1c it is squeezed into
// the cone behind the ship from which the ship can be seen at all.
static Vector3 chase_dir(const Game* g) {
    Vector3 d = dir_from_angles(g->chaseYaw, g->chasePitch);
    float v = traj_v(g, g->t);
    if (!g->chaseFrame || v <= 1.0f) return d;
    float thMax = 0.8f * asinf(1.0f / v);
    Vector3 tail = { -1, 0, 0 };
    float th = acosf(Clamp(Vector3DotProduct(d, tail), -1.0f, 1.0f));
    if (th <= thMax) return d;
    Vector3 perp = Vector3Subtract(d, Vector3Scale(tail, Vector3DotProduct(d, tail)));
    perp = Vector3Length(perp) > 1e-4f ? Vector3Normalize(perp) : (Vector3){ 0, 1, 0 };
    return Vector3Add(Vector3Scale(tail, cosf(thMax)), Vector3Scale(perp, sinf(thMax)));
}

static void camera_frame(const Game* g, Vector3* pos, Vector3* fwd, Vector3* right, Vector3* up) {
    if (g->cam == CAM_CHASE) {
        Vector3 d = chase_dir(g);
        Vector3 ship = { traj_x(g, g->t), 0, 0 };
        float want = fmaxf(g->chaseDist, chase_min_dist(g));
        float dist = want;
        Vector3 img = ship;
        bool seen = false;
        if (g->chaseFrame) {
            // Back off until the IMAGE is `want` away (from behind at constant v that
            // is want*(1+v); a few fixed-point steps also cover speed-up and slow-down).
            dist = want * (1.0f + traj_v(g, g->t));
            for (int it = 0; it < 6; it++) {
                Vector3 c = Vector3Add(ship, Vector3Scale(d, dist));
                if (!apparent_ship(g, c, g->t, &img)) break;
                seen = true;
                float a = Vector3Distance(img, c);
                if (a < 0.1f) break;
                dist = Clamp(dist * want / a, chase_min_dist(g), 400.0f);
            }
        }
        *pos = Vector3Add(ship, Vector3Scale(d, dist));
        *fwd = Vector3Negate(d);
        if (seen && apparent_ship(g, *pos, g->t, &img) && Vector3Distance(img, *pos) > 0.5f)
            *fwd = Vector3Normalize(Vector3Subtract(img, *pos));   // aim at what you'd see
    } else if (g->cam == CAM_SHIP) {
        Vector3 d = dir_from_angles(g->shipYaw, g->shipPitch);
        Vector3 ship = { traj_x(g, g->t), 0, 0 };
        float s = fminf(g->shipDist, ship_cam_max_proper(g));
        *pos = Vector3Add(ship, Vector3Scale(d, (float)proper_to_coord(g, s)));
        *fwd = Vector3Negate(d);
    } else {
        *pos = g->obsPos;
        *fwd = dir_from_angles(g->obsYaw, g->obsPitch);
    }
    *right = Vector3Normalize(Vector3CrossProduct(*fwd, (Vector3){ 0, 1, 0 }));
    *up = Vector3CrossProduct(*right, *fwd);
}

static void observer_preset(Game* g, int which) {
    Vector3 target;
    switch (which) {
    case CAM_DEPART: g->obsPos = DEPART_OBS; target = (Vector3){ 2.0f, 0, 0 }; break;
    default:         g->obsPos = ARRIVE_OBS; target = (Vector3){ PATH_LEN * 0.55f, 0, 0 }; break;
    }
    angles_from_dir(Vector3Normalize(Vector3Subtract(target, g->obsPos)), &g->obsYaw, &g->obsPitch);
    g->fov = 70.0f;
}

static void select_camera(Game* g, int which) {
    g->cam = which;
    if (which == CAM_SHIP) g->fov = 80.0f;
    else if (which == CAM_CHASE) g->fov = 70.0f;
    else observer_preset(g, which);
}

// ---- scene (journey frame: x = direction of travel) ---------------------------------
static void add_body(Game* g, WorldBody b) {
    if (g->numBodies < WARP_MAX_BODIES) {
        b.axis = Vector3Normalize(b.axis);
        g->bodies[g->numBodies++] = b;
    }
}

static void build_scene(Game* g) {
    g->numBodies = 0;
    if (g->scene == SCENE_INTERSTELLAR) {
        // Leaving one star for another. Home star and planet behind the start, field
        // stars passed on the way (a red dwarf, a white dwarf, a distant red giant), and a
        // binary with a ringed giant and an icy moon at the destination. For stars, c2 is
        // the colour of their light. Every star lights the scene (scene.glsl).
        add_body(g, (WorldBody){ "Hearth", {-70, 10, -45}, 10, 0, {1.0f, 0.85f, 0.60f}, {1.0f, 0.95f, 0.85f}, 0, 0, {0, 1, 0} });
        add_body(g, (WorldBody){ "Ashfall", {10, -16, -20}, 7, 1, {0.55f, 0.45f, 0.30f}, {0.05f, 0.12f, 0.28f}, 0, 0, {0.1f, 1, 0} });
        add_body(g, (WorldBody){ "Ember", {70, 26, 38}, 2.0f, 0, {1.0f, 0.42f, 0.18f}, {1.0f, 0.55f, 0.30f}, 0, 0, {0, 1, 0} });
        add_body(g, (WorldBody){ "Pale", {105, -18, -30}, 0.6f, 0, {0.85f, 0.90f, 1.0f}, {0.80f, 0.88f, 1.0f}, 0, 0, {0, 1, 0} });
        add_body(g, (WorldBody){ "Mordant", {900, 400, -1600}, 80, 0, {1.0f, 0.35f, 0.12f}, {1.0f, 0.50f, 0.25f}, 0, 0, {0, 1, 0} });
        add_body(g, (WorldBody){ "Lumen A", {PATH_LEN + 75, 22, 40}, 9, 0, {0.75f, 0.85f, 1.0f}, {0.80f, 0.88f, 1.0f}, 0, 0, {0, 1, 0} });
        add_body(g, (WorldBody){ "Lumen B", {PATH_LEN + 55, -24, -40}, 4.5f, 0, {1.0f, 0.60f, 0.30f}, {1.0f, 0.70f, 0.45f}, 0, 0, {0, 1, 0} });
        add_body(g, (WorldBody){ "Tethys", {PATH_LEN + 25, -10, 34}, 8, 2, {0.35f, 0.60f, 0.65f}, {0.45f, 0.35f, 0.60f}, 11, 17, {0.2f, 1, -0.1f} });
        add_body(g, (WorldBody){ "Frost", {PATH_LEN + 12, 9, 20}, 2.5f, 3, {0.85f, 0.92f, 1.0f}, {0.50f, 0.62f, 0.75f}, 0, 0, {0, 1, 0} });
        return;
    }
    add_body(g, (WorldBody){ "Sun", {120, -60, -900}, 60, 0, {1.0f, 0.82f, 0.55f}, {0, 0, 0}, 0, 0, {0, 1, 0} });
    add_body(g, (WorldBody){ "Thalassa", {-34, -30, -28}, 18, 1, {0.35f, 0.42f, 0.22f}, {0.03f, 0.10f, 0.25f}, 0, 0, {0.1f, 1, 0} });
    add_body(g, (WorldBody){ "Tamsin", {PATH_LEN + 70, -30, -75}, 45, 2, {0.80f, 0.62f, 0.42f}, {0.45f, 0.30f, 0.20f}, 62, 105, {0.25f, 1, 0.15f} });
    add_body(g, (WorldBody){ "Tamsin b", {PATH_LEN + 20, 25, -60}, 6, 3, {0.55f, 0.55f, 0.58f}, {0.30f, 0.29f, 0.30f}, 0, 0, {0, 1, 0} });
    add_body(g, (WorldBody){ "Rime", {-420, 220, 640}, 30, 3, {0.80f, 0.90f, 0.95f}, {0.45f, 0.65f, 0.80f}, 0, 0, {0, 1, 0.3f} });
    add_body(g, (WorldBody){ "Cinder", {60, 40, 260}, 9, 1, {0.65f, 0.30f, 0.15f}, {0.35f, 0.15f, 0.08f}, 0, 0, {0, 1, 0} });
    add_body(g, (WorldBody){ "Nereid", {950, -220, 850}, 70, 2, {0.30f, 0.50f, 0.80f}, {0.15f, 0.25f, 0.55f}, 95, 120, {-0.3f, 1, 0.2f} });
}

static void upload_scene(Game* g) {
    GpuBody gb[WARP_MAX_BODIES];
    for (int i = 0; i < g->numBodies; i++) {
        const WorldBody* b = &g->bodies[i];
        gb[i] = (GpuBody){
            { b->pos.x, b->pos.y, b->pos.z, b->radius },
            { b->c1.x, b->c1.y, b->c1.z, (float)b->type },
            { b->c2.x, b->c2.y, b->c2.z, b->ringIn },
            { b->axis.x, b->axis.y, b->axis.z, b->ringOut } };
    }
    warp_renderer_set_bodies(g->rr, gb, g->numBodies);
}

// ---- lifecycle ---------------------------------------------------------------------------
Game* game_create(const char* shader_dir) {
    Game* g = (Game*)calloc(1, sizeof *g);
    if (!g) return NULL;
    g->rr = warp_renderer_create(GetScreenWidth(), GetScreenHeight(), shader_dir);
    if (!g->rr) { free(g); return NULL; }
    game_set_scene(g, SCENE_SOLAR);
    g->vMax = 4.0f;
    g->R = 2.2f;
    g->sigma = 6.0f;
    g->alpha = 4.0f;
    g->t = t_min();
    g->playRate = 4.0f;
    g->playing = true;
    g->shipYaw = -2.45f; g->shipPitch = 0.30f; g->shipDist = 1.6f;   // sunlit side
    g->chaseYaw = PI + 0.12f; g->chasePitch = 0.12f; g->chaseDist = 5.0f;   // just behind it
    g->chaseFrame = true;
    select_camera(g, CAM_SHIP);
    g->doppler = true;
    g->hud = true;
    g->info = true;
    g->exposure = 1.0f;
    g->help = true;   // controls stay on screen until F1 / ? hides them
    g->mouseCaptured = true;
#if defined(PLATFORM_WEB)
    g->scaleIdx = 2;   // 50%: browsers and laptop GPUs are slower, F2 to change
#endif
    DisableCursor();
    return g;
}

void game_set_scene(Game* g, int scene) {
    g->scene = ((scene % SCENE_COUNT) + SCENE_COUNT) % SCENE_COUNT;
    build_scene(g);
    upload_scene(g);
}

void game_destroy(Game* g) {
    if (!g) return;
    warp_renderer_destroy(g->rr);
    free(g);
}

static void toast(Game* g, const char* text) {
    snprintf(g->msg, sizeof g->msg, "%s", text);
    g->msgTimer = 3.0f;
}

// ---- timeline geometry (shared by HUD drawing and mouse seeking) -------------------------
static Rectangle timeline_rect(void) {
    int sw = GetScreenWidth(), sh = GetScreenHeight();
    return (Rectangle){ 30.0f, (float)sh - 46.0f, (float)sw - 60.0f, 14.0f };
}
static float timeline_x(const Game* g, float t) {
    Rectangle r = timeline_rect();
    return r.x + r.width * (t - t_min()) / (t_max(g) - t_min());
}

// ---- update ------------------------------------------------------------------------------------
void game_update(Game* g, float dt) {
    g->clock += dt;
    if (g->helpTimer > 0) g->helpTimer -= dt;
    if (g->msgTimer > 0) g->msgTimer -= dt;

    if (IsKeyPressed(KEY_TAB)) {
        g->mouseCaptured = !g->mouseCaptured;
        if (g->mouseCaptured) DisableCursor(); else EnableCursor();
    }

    // ---- timeline
    if (IsKeyPressed(KEY_SPACE)) g->playing = !g->playing;
    if (IsKeyPressed(KEY_UP))   g->playRate = fminf(40.0f, g->playRate * 1.5f);
    if (IsKeyPressed(KEY_DOWN)) g->playRate = fmaxf(0.1f, g->playRate / 1.5f);
    float scrub = (IsKeyDown(KEY_LEFT_SHIFT) ? 4.0f : 1.0f) * fmaxf(g->playRate, 2.0f) * 2.0f * dt;
    if (IsKeyDown(KEY_RIGHT)) g->t += scrub;
    if (IsKeyDown(KEY_LEFT))  g->t -= scrub;
    if (IsKeyPressed(KEY_HOME)) g->t = t_min();
    if (IsKeyPressed(KEY_END))  g->t = t_arrive(g) - T_ACCEL - 3.0f;
    if (g->playing) g->t += g->playRate * dt;
    Rectangle tr = timeline_rect();
    bool seeking = false;
    if (!g->mouseCaptured && IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
        Vector2 m = GetMousePosition();
        if (m.y > tr.y - 40 && m.y < tr.y + tr.height + 14) {
            g->t = t_min() + (m.x - tr.x) / tr.width * (t_max(g) - t_min());
            seeking = true;
        }
    }
    if (g->t > t_max(g)) { g->t = t_max(g); g->playing = false; }
    if (g->t < t_min()) g->t = t_min();

    // ---- cameras
    if (IsKeyPressed(KEY_ONE))   select_camera(g, CAM_SHIP);
    if (IsKeyPressed(KEY_TWO))   select_camera(g, CAM_DEPART);
    if (IsKeyPressed(KEY_THREE)) select_camera(g, CAM_ARRIVE);
    if (IsKeyPressed(KEY_FOUR))  select_camera(g, CAM_CHASE);

    Vector2 md = g->mouseCaptured ? GetMouseDelta() : (Vector2){ 0, 0 };
    if (!g->mouseCaptured && !seeking && IsMouseButtonDown(MOUSE_BUTTON_LEFT)) md = GetMouseDelta();
    const float sens = 0.0025f;
    float wheel = GetMouseWheelMove();
    if (g->cam == CAM_SHIP) {
        g->shipYaw += md.x * sens;
        g->shipPitch = Clamp(g->shipPitch + md.y * sens, -1.5f, 1.5f);
        g->shipDist = Clamp(g->shipDist * powf(0.9f, wheel), 0.9f, ship_cam_max_proper(g));
    } else if (g->cam == CAM_CHASE) {
        g->chaseYaw += md.x * sens;
        g->chasePitch = Clamp(g->chasePitch + md.y * sens, -1.5f, 1.5f);
        g->chaseDist = Clamp(g->chaseDist * powf(0.9f, wheel), chase_min_dist(g), 60.0f);
        if (IsKeyPressed(KEY_V)) {
            g->chaseFrame = !g->chaseFrame;
            toast(g, g->chaseFrame ? "Chase: keep the ship's image in view" : "Chase: fixed offset from the true position (the image can drift away)");
        }
    } else {
        g->obsYaw += md.x * sens;
        g->obsPitch = Clamp(g->obsPitch - md.y * sens, -1.5f, 1.5f);
        g->fov = Clamp(g->fov - wheel * 5.0f, 20.0f, 130.0f);
        Vector3 f = dir_from_angles(g->obsYaw, g->obsPitch);
        Vector3 r = Vector3Normalize(Vector3CrossProduct(f, (Vector3){ 0, 1, 0 }));
        float sp = (IsKeyDown(KEY_LEFT_SHIFT) ? 40.0f : 8.0f) * dt;
        if (IsKeyDown(KEY_W)) g->obsPos = Vector3Add(g->obsPos, Vector3Scale(f, sp));
        if (IsKeyDown(KEY_S)) g->obsPos = Vector3Subtract(g->obsPos, Vector3Scale(f, sp));
        if (IsKeyDown(KEY_D)) g->obsPos = Vector3Add(g->obsPos, Vector3Scale(r, sp));
        if (IsKeyDown(KEY_A)) g->obsPos = Vector3Subtract(g->obsPos, Vector3Scale(r, sp));
        if (IsKeyDown(KEY_E)) g->obsPos.y += sp;
        if (IsKeyDown(KEY_Q)) g->obsPos.y -= sp;
    }

    // ---- journey + look
    if (IsKeyPressed(KEY_PAGE_UP) || IsKeyPressed(KEY_PAGE_DOWN)) {
        g->vMax = Clamp(g->vMax * (IsKeyPressed(KEY_PAGE_UP) ? 1.25f : 0.8f), 0.3f, 25.0f);
        char tt[96];
        snprintf(tt, sizeof tt, "Cruise speed %.2f c  (trip takes %.1f)", g->vMax, PATH_LEN / g->vMax);
        toast(g, tt);
    }
    if (IsKeyDown(KEY_RIGHT_BRACKET)) g->R = fminf(6.0f, g->R * (1.0f + dt));
    if (IsKeyDown(KEY_LEFT_BRACKET))  g->R = fmaxf(1.2f, g->R * (1.0f - dt));
    if (IsKeyDown(KEY_EQUAL)) g->sigma = fminf(30.0f, g->sigma * (1.0f + dt));
    if (IsKeyDown(KEY_MINUS)) g->sigma = fmaxf(1.5f, g->sigma * (1.0f - dt));
    if (IsKeyDown(KEY_PERIOD)) g->exposure = fminf(8.0f, g->exposure * (1.0f + dt));
    if (IsKeyDown(KEY_COMMA))  g->exposure = fmaxf(0.1f, g->exposure * (1.0f - dt));

    if (IsKeyPressed(KEY_C)) select_camera(g, g->cam == CAM_SHIP ? CAM_DEPART : CAM_SHIP);
    if (IsKeyPressed(KEY_K)) {
        g->pocket = !g->pocket;
        char tt[160];
        if (g->pocket) snprintf(tt, sizeof tt, "Van Den Broeck pocket ON: inside is %.1fx bigger than outside (9 / 0 change it)", 1 + pocket_alpha(g));
        else snprintf(tt, sizeof tt, "Van Den Broeck pocket OFF: plain Alcubierre bubble");
        toast(g, tt);
    }
    if (g->pocket && (IsKeyPressed(KEY_NINE) || IsKeyPressed(KEY_ZERO))) {
        g->alpha = Clamp(pocket_alpha(g) * (IsKeyPressed(KEY_ZERO) ? 1.25f : 0.8f), 0.5f, 40.0f);
        char tt[160];
        snprintf(tt, sizeof tt, "Pocket: inside is %.1fx bigger than outside (alpha = %.1f)", 1 + pocket_alpha(g), pocket_alpha(g));
        toast(g, tt);
    }
    if (IsKeyPressed(KEY_N)) {
        game_set_scene(g, g->scene + 1);
        char tt[96];
        snprintf(tt, sizeof tt, "Scene: %s", SCENE_NAMES[g->scene]);
        toast(g, tt);
    }
    if (IsKeyPressed(KEY_B)) g->doppler = !g->doppler;
    if (IsKeyPressed(KEY_G)) g->glow = !g->glow;
    if (IsKeyPressed(KEY_H)) g->hud = !g->hud;
    if (IsKeyPressed(KEY_I)) g->info = !g->info;
    // F1/F2 also have letter keys: Mac keyboards send F-keys as media keys
    if (IsKeyPressed(KEY_F1) || IsKeyPressed(KEY_SLASH)) { g->help = !g->help; g->helpTimer = 0; }
    if (IsKeyPressed(KEY_F2) || IsKeyPressed(KEY_R)) {
        g->scaleIdx = (g->scaleIdx + 1) % 4;
        char tt[64];
        snprintf(tt, sizeof tt, "Render scale %d%%", (int)(RENDER_SCALES[g->scaleIdx] * 100));
        toast(g, tt);
    }
#if defined(PLATFORM_WEB)
    // F5/F11/F12 belong to the browser (reload, fullscreen, dev tools)
    if (IsKeyPressed(KEY_P)) g->shotPending = true;
#else
    if (IsKeyPressed(KEY_F5)) toast(g, warp_renderer_reload(g->rr) ? "Shaders reloaded" : "Shader reload FAILED - see console, keeping old");
    if (IsKeyPressed(KEY_F11)) ToggleBorderlessWindowed();
    if (IsKeyPressed(KEY_F12) || IsKeyPressed(KEY_P)) g->shotPending = true;
#endif
}

// ---- render ---------------------------------------------------------------------------------------
static void render_view(Game* g, int w, int h) {
    warp_renderer_resize(g->rr, w, h);
    WarpFrame f = { 0 };
    camera_frame(g, &f.camPos, &f.camFwd, &f.camRight, &f.camUp);
    f.tNow = g->t;
    f.tanHalfFov = tanf(g->fov * 0.5f * DEG2RAD);
    f.aspect = (float)w / (float)h;
    f.bubX = (Vector3){ 1, 0, 0 };
    f.bubY = (Vector3){ 0, 1, 0 };
    f.bubZ = (Vector3){ 0, 0, 1 };
    f.R = g->R;
    f.sigma = g->sigma;
    f.vMax = g->vMax;
    f.tA = T_DEPART;
    f.tB = t_arrive(g);
    f.tauA = T_ACCEL;
    f.pathLen = PATH_LEN;
    f.pocket = g->pocket;
    f.pAlpha = pocket_alpha(g);
    f.pR = pocket_Rt(g);
    f.pD = pocket_Rt(g);
    f.pN = (float)POCKET_N;
    pocket_trap(g, &f.pRcrit, &f.pBcrit);
    f.tol = 1e-4f;
    f.maxSteps = 600;
    f.showShip = 1;
    f.doppler = g->doppler;
    f.glowGain = g->glow ? 0.6f : 0.0f;
    f.exposure = g->exposure;
    f.time = g->clock;
    f.skyStyle = g->scene == SCENE_INTERSTELLAR ? 1 : 0;
    warp_renderer_render(g->rr, &f);
}

static void save_screenshot(Game* g) {
    Image im = LoadImageFromTexture(warp_renderer_texture(g->rr));
    char name[256];
    time_t now = time(NULL);
#if defined(PLATFORM_WEB)
    // write into the in-memory file system, then hand it to the browser as a download
    strftime(name, sizeof name, "warp_%Y%m%d_%H%M%S.png", localtime(&now));
    bool ok = ExportImage(im, name);
    if (ok) EM_ASM({
        var n = UTF8ToString($0);
        var data = FS.readFile(n);
        var a = document.createElement('a');
        a.href = URL.createObjectURL(new Blob([data], { type: 'image/png' }));
        a.download = n;
        document.body.appendChild(a); a.click(); a.remove();
        FS.unlink(n);
    }, name);
#else
    strftime(name, sizeof name, "screenshots/warp_%Y%m%d_%H%M%S.png", localtime(&now));
    if (!DirectoryExists("screenshots")) MakeDirectory("screenshots");
    bool ok = ExportImage(im, name);
#endif
    UnloadImage(im);
    char m[300];
    snprintf(m, sizeof m, ok ? "Saved %s (no HUD)" : "Could not save %s", name);
    toast(g, m);
}

typedef struct { float t; const char* label; Color c; } TimelineEvent;

static void draw_timeline(Game* g) {
    Rectangle r = timeline_rect();
    float tb = t_arrive(g);
    DrawRectangle((int)r.x - 10, (int)r.y - 52, (int)r.width + 20, 80, Fade(BLACK, 0.55f));
    // speed profile above the bar, with the light-speed line
    float vTop = fmaxf(g->vMax, 1.0f);
    float plotH = 34.0f, base = r.y - 6.0f;
    float y1c = base - plotH / vTop;
    DrawLine((int)r.x, (int)y1c, (int)(r.x + r.width), (int)y1c, Fade((Color){ 255, 170, 120, 255 }, 0.5f));
    DrawText("c", (int)(r.x + r.width) - 10, (int)y1c - 11, 10, (Color){ 255, 170, 120, 220 });
    Vector2 prev = { 0, 0 };
    for (int i = 0; i <= 300; i++) {
        float t = t_min() + (t_max(g) - t_min()) * (float)i / 300.0f;
        float v = traj_v(g, t);
        Vector2 p = { timeline_x(g, t), base - plotH * v / vTop };
        if (i) DrawLineEx(prev, p, 2.0f, v > 1.0f ? (Color){ 255, 140, 230, 255 } : (Color){ 140, 210, 255, 255 });
        prev = p;
    }
    DrawRectangleRec(r, Fade(DARKGRAY, 0.8f));
    DrawRectangle((int)r.x, (int)r.y, (int)(timeline_x(g, g->t) - r.x), (int)r.height, Fade(SKYBLUE, 0.5f));

    TimelineEvent ev[4];
    int n = 0;
    ev[n++] = (TimelineEvent){ T_DEPART, "departs", WHITE };
    ev[n++] = (TimelineEvent){ tb, "arrives", WHITE };
    if (g->cam == CAM_DEPART || g->cam == CAM_ARRIVE) {   // when light from those events reaches this observer
        float dDep = Vector3Length(g->obsPos);
        float dArr = Vector3Distance(g->obsPos, (Vector3){ PATH_LEN, 0, 0 });
        ev[n++] = (TimelineEvent){ T_DEPART + dDep, "you see it leave", YELLOW };
        ev[n++] = (TimelineEvent){ tb + dArr, "you see it arrive", YELLOW };
    }
    for (int i = 0; i < n; i++) {
        int x = (int)timeline_x(g, ev[i].t);
        DrawLine(x, (int)r.y - 2, x, (int)(r.y + r.height + 2), ev[i].c);
        DrawText(ev[i].label, x + 3, (int)(r.y + r.height + 3), 10, ev[i].c);
    }
    int cx = (int)timeline_x(g, g->t);
    DrawRectangle(cx - 2, (int)r.y - 4, 4, (int)r.height + 8, RAYWHITE);
}

// ---- info box: what this camera is and what you are seeing right now -----------------
// Word-wraps `text` ('\n' starts a new paragraph) into `width`; returns the height used.
static int wrap_text(const char* text, int x, int y, int width, int fs, int lh, Color c, bool draw) {
    char line[640] = "", word[128];
    int h = 0;
    const char* p = text;
    while (*p) {
        int n = 0;
        while (p[n] && p[n] != ' ' && p[n] != '\n' && n < 127) n++;
        memcpy(word, p, (size_t)n); word[n] = '\0';
        char trial[640];
        snprintf(trial, sizeof trial, "%s%s%s", line, line[0] ? " " : "", word);
        if (line[0] && MeasureText(trial, fs) > width) {
            if (draw) DrawText(line, x, y + h, fs, c);
            h += lh;
            snprintf(line, sizeof line, "%s", word);
        } else {
            snprintf(line, sizeof line, "%s", trial);
        }
        p += n;
        if (*p == ' ') p++;
        else if (*p == '\n') {
            if (draw && line[0]) DrawText(line, x, y + h, fs, c);
            h += lh + lh / 3;
            line[0] = '\0';
            p++;
        }
    }
    if (line[0]) { if (draw) DrawText(line, x, y + h, fs, c); h += lh; }
    return h;
}

static void info_text(const Game* g, const char** title, char* out, size_t cap) {
    float t = g->t, v = traj_v(g, t), tb = t_arrive(g);
    float cone = v > 1.0f ? asinf(1.0f / v) * RAD2DEG : 90.0f;
    switch (g->cam) {
    case CAM_SHIP:
        *title = "Riding along inside the bubble";
        snprintf(out, cap, "The camera floats in the flat region inside the bubble, beside the ship. Only the space "
                 "around the bubble is warped: inside, nobody feels any acceleration.\n%s",
                 t <= T_DEPART ? "Waiting to depart. Spacetime is still flat, so the sky looks normal." :
                 t >= tb ? "Arrived. The bubble has switched off and the sky is back to normal." :
                 v < 1.0f ? "Below light speed. Stars ahead crowd toward the nose and turn blue; stars behind "
                            "spread out and turn red. Orbit with the mouse to look around." :
                            "Faster than light. Look back: black, because light from behind can't catch the bubble. "
                            "Look ahead: the sky is squeezed into a bright blue patch. Look sideways: the sky splits "
                            "into a blue half and a black half.");
        break;
    case CAM_DEPART: {
        float dNow = Vector3Distance(g->obsPos, (Vector3){ traj_x(g, t), 0, 0 });
        float tSee = T_DEPART + Vector3Length(g->obsPos);
        *title = "Watching it leave (observer at the departure point)";
        if (t < T_DEPART)
            snprintf(out, cap, "You're standing still near the departure point. The ship waits in its bubble %.0f away; "
                     "its light takes %.0f to reach you, so what you see is (nearly) where it is.", dNow, dNow);
        else if (t < tSee)
            snprintf(out, cap, "The ship has already set off, but light from the departure hasn't reached you yet, so you "
                     "still see it sitting there. That changes at t = %.0f (the yellow marker).", tSee);
        else
            snprintf(out, cap, "You see the bubble form and pull away. You're behind it, so its light keeps reaching you: "
                     "the shrinking, reddening image shows where it was long ago.\nIt is really %.0f away now%s.",
                     dNow, t >= tb ? ", and has already arrived" : "");
        break;
    }
    case CAM_ARRIVE: {
        float dArr = Vector3Distance(g->obsPos, (Vector3){ PATH_LEN, 0, 0 });
        float tFirst = tb + dArr, tDep = T_DEPART + Vector3Length(g->obsPos);
        *title = "Watching it arrive (observer looking back down the route)";
        if (t < tb)
            snprintf(out, cap, "Nothing to see. The ship is on its way, but faster than light it is ahead of its own light, "
                     "so you can't see it coming.\nIt stops at the arrival point (%.0f from you) at t = %.0f.", dArr, tb);
        else if (t < tFirst)
            snprintf(out, cap, "Still nothing, but the ship is already here, %.0f from you. Its light gets here at t = %.0f "
                     "(the yellow marker).", dArr, tFirst);
        else if (t < tFirst + 3.0f)
            snprintf(out, cap, "The arrival. The flash is light that piled up on the front of the bubble during the trip, "
                     "released when it stopped.");
        else if (t < tDep)
            snprintf(out, cap, "The bubble moving away is the trip played BACKWARDS. Light from earlier in the trip had "
                     "further to travel, so it gets here later. The ship that stays put is the real one; the dark red "
                     "bubble is an image of where it was.\nThe replay reaches the departure point at t = %.0f.", tDep);
        else
            snprintf(out, cap, "Light from the departure itself has now arrived: the backwards replay has run all the way "
                     "back to the start. You have seen the whole trip, in reverse.");
        break;
    }
    default: {
        Vector3 d = chase_dir(g);
        float fromTail = acosf(Clamp(-d.x, -1.0f, 1.0f)) * RAD2DEG;
        const char* now;
        char buf[400];
        if (v <= 0.0f)
            now = "At rest, the image and the real ship are in the same place.";
        else if (!g->chaseFrame && v > 1.0f && fromTail > cone) {
            snprintf(buf, sizeof buf, "From here the ship is invisible: no light gets out ahead of a faster-than-light "
                     "bubble. Orbit to within %.0f deg of its tail, or press V.", cone);
            now = buf;
        } else if (!g->chaseFrame)
            now = "The camera keeps a fixed offset from the REAL position, so the image drifts back and can leave the "
                  "view as it speeds up. V keeps it framed.";
        else if (v < 1.0f)
            now = "Moving: the image lags behind the real ship. The camera aims at the image and backs off so it "
                  "stays the same size (V turns this off).";
        else {
            snprintf(buf, sizeof buf, "Faster than light: no light gets out ahead of the bubble, so the ship is only "
                     "visible from within %.0f deg of its tail; the camera stays in that cone. It looks bigger than at "
                     "rest because the bubble wall acts like a magnifying lens.", cone);
            now = buf;
        }
        *title = "Chase camera (outside the bubble)";
        snprintf(out, cap, "Nothing can keep pace with the bubble outside it, so each frame shows what someone standing "
                 "still at the camera's spot would see. That light left the ship a moment earlier: you see where it "
                 "was, not where it is.\n%s", now);
        break;
    }
    }
}

static void draw_info(const Game* g) {
    int sw = GetScreenWidth();
    const char* title = "";
    char body[1400];
    info_text(g, &title, body, sizeof body);
    if (g->pocket) {
        size_t L = strlen(body);
        float a = pocket_alpha(g), Rt = pocket_Rt(g);
        bool inside = g->cam == CAM_SHIP && fminf(g->shipDist, ship_cam_max_proper(g)) < (1 + a) * Rt;
        char view[300];
        if (inside)
            snprintf(view, sizeof view, "Its wall bends light like glass with a refractive index of %.0f: only a cone of the "
                     "outside gets in. Look sideways and light bounces off the wall: the ship mirrored, or black.", 1 + a);
        else
            snprintf(view, sizeof view, "From outside it is a small, strongly lensing bead around a tiny-looking ship. "
                     "With G on, its wall glows purple (negative energy) with a thin orange (positive) inner layer.");
        snprintf(body + L, sizeof body - L, "\nVan Den Broeck pocket (K): the ship sits in a region %.1fx bigger inside "
                 "than outside, %.1f across inside but %.1f from outside. It doesn't depend on speed, so it is there "
                 "at rest. %s", 1 + a, 2 * (1 + a) * Rt, 2 * Rt, view);
    }
    int bw = (int)fminf(460.0f, sw * 0.45f), pad = 12, fs = 15, lh = 19;
    int th = wrap_text(title, 0, 0, bw - 2 * pad, 17, 21, WHITE, false);
    int bh = th + 6 + wrap_text(body, 0, 0, bw - 2 * pad, fs, lh, WHITE, false) + 2 * pad;
    int bx = sw - bw - 10, by = (int)timeline_rect().y - 62 - bh;
    if (by < 10) by = 10;
    if (g->help && by < 400) {        // would cover the help panel: use the left side instead
        bx = 10;
        if (by < 150) return;         // window too small for both: help wins
    }
    DrawRectangle(bx, by, bw, bh, Fade(BLACK, 0.6f));
    DrawRectangle(bx, by, 3, bh, (Color){ 140, 210, 255, 255 });
    wrap_text(title, bx + pad, by + pad, bw - 2 * pad, 17, 21, (Color){ 140, 210, 255, 255 }, true);
    wrap_text(body, bx + pad, by + pad + th + 6, bw - 2 * pad, fs, lh, RAYWHITE, true);
    DrawText("I hides this", bx + bw - pad - MeasureText("I hides this", 10), by + bh - 14, 10, GRAY);
}

static void draw_hud(Game* g) {
    int sw = GetScreenWidth();
    float v = traj_v(g, g->t);
    DrawRectangle(10, 10, 520, 132, Fade(BLACK, 0.55f));
    Color vc = v >= 1.0f ? (Color){ 255, 140, 230, 255 } : (Color){ 140, 210, 255, 255 };
    DrawText(TextFormat("t = %6.1f    v = %.2f c", g->t, v), 22, 18, 28, vc);
    DrawText(TextFormat("%s%s   playback x%.1f%s", phase_name(g, g->t), v >= 1.0f ? " (faster than light)" : "",
             g->playRate, g->playing ? "" : "   [PAUSED]"), 22, 52, 14, RAYWHITE);
    DrawText(TextFormat("camera: %s     scene: %s (N)", CAM_NAMES[g->cam], SCENE_NAMES[g->scene]), 22, 72, 14, LIGHTGRAY);
    if (g->cam == CAM_CHASE) {
        Vector3 d = chase_dir(g);
        float cone = v > 1.0f ? asinf(1.0f / v) * RAD2DEG : 180.0f;
        float fromTail = acosf(Clamp(-d.x, -1.0f, 1.0f)) * RAD2DEG;
        if (v > 1.0f && fromTail > cone)
            DrawText(TextFormat("faster than light: the ship can't be seen from here. Orbit to within %.0f deg of its tail", cone),
                     22, 90, 14, (Color){ 255, 170, 120, 255 });
        else if (g->chaseFrame && v > 1.0f)
            DrawText(TextFormat("above 1c it's only visible within %.0f deg of its tail: camera held in that cone (V)", cone),
                     22, 90, 14, LIGHTGRAY);
        else if (g->chaseFrame)
            DrawText("aimed at where you SEE the ship (light lags behind it): V for fixed offset", 22, 90, 14, LIGHTGRAY);
        else
            DrawText("fixed offset from the ship's true position (V to keep it framed)", 22, 90, 14, LIGHTGRAY);
    } else if (g->cam != CAM_SHIP) {
        float d = Vector3Distance(g->obsPos, (Vector3){ traj_x(g, g->t), 0, 0 });
        float tFirst = t_arrive(g) + Vector3Distance(g->obsPos, (Vector3){ PATH_LEN, 0, 0 });
        if (g->cam == CAM_ARRIVE && g->t < tFirst)
            DrawText(TextFormat("nothing to see yet: no light from the trip reaches you until t = %.0f", tFirst),
                     22, 90, 14, (Color){ 255, 220, 120, 255 });
        else
            DrawText(TextFormat("ship is really %.1f away: its light takes %.1f to get here", d, d), 22, 90, 14, LIGHTGRAY);
    } else {
        DrawText("inside the bubble: flat, free-falling, no g-forces", 22, 90, 14, LIGHTGRAY);
    }
    char pk[40] = "";
    if (g->pocket) snprintf(pk, sizeof pk, "   pocket x%.1f", 1 + pocket_alpha(g));
    DrawText(TextFormat("cruise %.2f c   bubble R %.1f   wall sharpness %.1f%s   %d fps",
             g->vMax, g->R, g->sigma, pk, GetFPS()), 22, 108, 14, GRAY);
    DrawText(g->help ? "F1 or ? hides the controls" : "F1 or ? shows the controls", 22, 126, 12, DARKGRAY);

    if (g->help || g->helpTimer > 0) {
        static const char* lines[] = {
            "SPACE        play / pause",
            "LEFT RIGHT   scrub (SHIFT faster)   UP DOWN  playback speed",
            "HOME / END   start / just before arrival",
            "TAB          free the mouse: click the timeline to seek",
            "1            ship camera (orbits inside the bubble)",
            "2 3          observers: at departure / at arrival looking back",
            "4            chase camera outside the bubble (V: keep it framed)",
            "mouse        orbit the ship (1, 4) / look around (2, 3)",
            "WASD QE      fly the observer (SHIFT faster)",
            "wheel        orbit distance (1, 4) / observer zoom (2, 3)",
            "PGUP PGDN    cruise speed      [ ]  bubble size",
            "- =          wall sharpness    , .  exposure",
            "B / G        Doppler colour / exotic-matter glow",
            "K            Van Den Broeck pocket     9 0  its size",
            "N            scene: inside a star system / between the stars",
            "I            info box: what this camera is showing",
#if defined(PLATFORM_WEB)
            "P            screenshot (no HUD), downloaded as a PNG",
            "H hide HUD   F2 / R render scale   F11 fullscreen",
#else
            "P / F12      screenshot (no HUD) -> screenshots/",
            "H hide HUD   F2 / R render scale   F5 shaders   F11 fullscreen",
#endif
        };
        int n = (int)(sizeof lines / sizeof lines[0]);
        int bw = 520, bh = n * 20 + 20, bx = sw - bw - 10, by = 10;
        DrawRectangle(bx, by, bw, bh, Fade(BLACK, 0.6f));
        for (int i = 0; i < n; i++) DrawText(lines[i], bx + 12, by + 10 + i * 20, 15, RAYWHITE);
    }
    if (g->info) draw_info(g);
    draw_timeline(g);
    if (g->msgTimer > 0) {
        int w = MeasureText(g->msg, 18);
        DrawRectangle(sw / 2 - w / 2 - 10, 150, w + 20, 30, Fade(BLACK, 0.6f));
        DrawText(g->msg, sw / 2 - w / 2, 156, 18, RAYWHITE);
    }
}

void game_draw(Game* g) {
    int sw = GetScreenWidth(), sh = GetScreenHeight();
    float s = RENDER_SCALES[g->scaleIdx];
    render_view(g, (int)(sw * s), (int)(sh * s));
    if (g->shotPending) { save_screenshot(g); g->shotPending = false; }

    BeginDrawing();
    ClearBackground(BLACK);
    warp_renderer_draw(g->rr, (Rectangle){ 0, 0, (float)sw, (float)sh });
    if (g->hud) draw_hud(g);
    EndDrawing();
}

// ---- offline output ------------------------------------------------------------------------------
static bool export_view(Game* g, const char* path) {
    render_view(g, 1280, 720);
    Image im = LoadImageFromTexture(warp_renderer_texture(g->rr));
    bool ok = ExportImage(im, path);
    UnloadImage(im);
    BeginDrawing(); EndDrawing();   // keep the (hidden) window serviced
    return ok;
}

typedef struct {
    const char* name;
    int cam;
    float t;                 // offset from the anchor event
    int anchor;              // 0 departure, 1 arrival, 2/3 = when this observer SEES departure/arrival
    float yaw, pitch, dist;  // ship and chase cameras only
    bool glow;
    bool pocket;
    int scene;               // SCENE_* (left out = solar)
} Shot;

int game_render_reference_shots(Game* g, const char* out_dir) {
    static const Shot shots[] = {
        // riding along: camera inside the bubble, behind / ahead / beside the ship
        { "01_ship_waiting",              CAM_SHIP,   -4.0f, 0, -2.45f, 0.30f, 1.6f, false, false, SCENE_SOLAR },
        { "02_ship_accelerating",         CAM_SHIP,    2.0f, 0, -2.45f, 0.30f, 1.6f, true, false, SCENE_SOLAR },
        { "03_ship_cruise",               CAM_SHIP,   15.0f, 0, -2.45f, 0.30f, 1.6f, false, false, SCENE_SOLAR },
        { "04_ship_cruise_looking_back",  CAM_SHIP,   15.0f, 0,  0.50f, 0.20f, 1.6f, false, false, SCENE_SOLAR },
        { "05_ship_cruise_side",          CAM_SHIP,   15.0f, 0, -1.57f, 0.10f, 1.6f, false, false, SCENE_SOLAR },
        { "06_ship_cruise_glow",          CAM_SHIP,   15.0f, 0, -2.45f, 0.30f, 1.6f, true, false, SCENE_SOLAR },
        { "07_ship_decelerating",         CAM_SHIP,   -2.0f, 1, -2.45f, 0.30f, 1.6f, true, false, SCENE_SOLAR },
        { "08_ship_arrived",              CAM_SHIP,    6.0f, 1, -2.45f, 0.30f, 1.6f, false, false, SCENE_SOLAR },
        // departure observer, timed from when the departure's light reaches them
        { "10_depart_obs_waiting",        CAM_DEPART, -3.0f, 2, 0, 0, 0, false, false, SCENE_SOLAR },
        { "11_depart_obs_bubble_forms",   CAM_DEPART,  2.5f, 2, 0, 0, 0, true, false, SCENE_SOLAR },
        { "12_depart_obs_leaving",        CAM_DEPART,  6.0f, 2, 0, 0, 0, false, false, SCENE_SOLAR },
        { "13_depart_obs_receding",       CAM_DEPART, 12.0f, 2, 0, 0, 0, false, false, SCENE_SOLAR },
        { "14_depart_obs_receding_glow",  CAM_DEPART, 12.0f, 2, 0, 0, 0, true, false, SCENE_SOLAR },
        // arrival observer, timed from when the arrival's light reaches them
        { "20_arrive_obs_already_here",   CAM_ARRIVE, -6.0f, 3, 0, 0, 0, false, false, SCENE_SOLAR },
        { "21_arrive_obs_first_glimpse", CAM_ARRIVE, -0.6f, 3, 0, 0, 0, false, false, SCENE_SOLAR },
        { "22_arrive_obs_appears",        CAM_ARRIVE,  0.6f, 3, 0, 0, 0, false, false, SCENE_SOLAR },
        { "23_arrive_obs_trip_in_reverse",CAM_ARRIVE,  3.0f, 3, 0, 0, 0, false, false, SCENE_SOLAR },
        { "24_arrive_obs_ghost_receding", CAM_ARRIVE, 10.0f, 3, 0, 0, 0, false, false, SCENE_SOLAR },
        // beside the route: it has already passed by the time you see anything
        // chase camera outside the bubble (orbiting the true position)
        { "30_chase_waiting",             CAM_CHASE,  -4.0f, 0, PI + 0.9f, 0.25f, 7.0f, false, false, SCENE_SOLAR },
        { "31_chase_cruise_behind",       CAM_CHASE,  15.0f, 0, PI + 0.12f, 0.12f, 7.0f, false, false, SCENE_SOLAR },
        { "32_chase_cruise_side_invisible",        CAM_CHASE,  15.0f, 0, PI * 0.5f, 0.15f, 7.0f, false, false, SCENE_SOLAR },
        { "33_chase_decelerating",        CAM_CHASE,  -2.0f, 1, PI + 0.12f, 0.12f, 7.0f, false, false, SCENE_SOLAR },
        // Van Den Broeck pocket: there before departure, unlike the Alcubierre bubble
        { "40_pocket_ship_waiting",          CAM_SHIP,  -4.0f, 0, -2.45f, 0.30f, 1.6f, false, true, SCENE_SOLAR },
        { "41_pocket_ship_looking_sideways", CAM_SHIP,  -4.0f, 0, -1.57f, 0.10f, 1.6f, false, true, SCENE_SOLAR },
        { "42_pocket_chase_parked",          CAM_CHASE, -4.0f, 0, PI + 0.9f, 0.25f, 5.0f, false, true, SCENE_SOLAR },
        { "43_pocket_chase_parked_glow",     CAM_CHASE, -4.0f, 0, PI + 0.9f, 0.25f, 5.0f, true,  true, SCENE_SOLAR },
        { "44_pocket_ship_cruise",           CAM_SHIP,  15.0f, 0, -2.45f, 0.30f, 1.6f, false, true, SCENE_SOLAR },
        { "45_pocket_chase_cruise_behind",   CAM_CHASE, 15.0f, 0, PI + 0.12f, 0.12f, 5.0f, false, true, SCENE_SOLAR },
        // interstellar scene: same trip, between two stars
        { "50_interstellar_ship_waiting",       CAM_SHIP,   -4.0f, 0, -2.45f, 0.30f, 1.6f, false, false, SCENE_INTERSTELLAR },
        { "51_interstellar_ship_cruise",        CAM_SHIP,   15.0f, 0, -2.45f, 0.30f, 1.6f, false, false, SCENE_INTERSTELLAR },
        { "52_interstellar_ship_looking_back",  CAM_SHIP,   15.0f, 0,  0.50f, 0.20f, 1.6f, false, false, SCENE_INTERSTELLAR },
        { "53_interstellar_ship_arrived",       CAM_SHIP,    6.0f, 1, -2.45f, 0.30f, 1.6f, false, false, SCENE_INTERSTELLAR },
        { "54_interstellar_depart_obs_leaving", CAM_DEPART,  6.0f, 2, 0, 0, 0, false, false, SCENE_INTERSTELLAR },
        { "55_interstellar_arrive_obs_reverse", CAM_ARRIVE,  3.0f, 3, 0, 0, 0, false, false, SCENE_INTERSTELLAR },
        { "56_interstellar_chase_cruise",       CAM_CHASE,  15.0f, 0, PI + 0.12f, 0.12f, 7.0f, false, false, SCENE_INTERSTELLAR },
    };
    int n = (int)(sizeof shots / sizeof shots[0]), written = 0;
    if (!DirectoryExists(out_dir)) MakeDirectory(out_dir);
    for (int i = 0; i < n; i++) {
        const Shot* s = &shots[i];
        select_camera(g, s->cam);
        if (s->cam == CAM_SHIP) { g->shipYaw = s->yaw; g->shipPitch = s->pitch; g->shipDist = s->dist; }
        if (s->cam == CAM_CHASE) { g->chaseYaw = s->yaw; g->chasePitch = s->pitch; g->chaseDist = s->dist; }
        float anchorT = T_DEPART;
        if (s->anchor == 1) anchorT = t_arrive(g);
        if (s->anchor == 2) anchorT = T_DEPART + Vector3Length(g->obsPos);
        if (s->anchor == 3) anchorT = t_arrive(g) + Vector3Distance(g->obsPos, (Vector3){ PATH_LEN, 0, 0 });
        g->t = anchorT + s->t;
        g->glow = s->glow;
        g->pocket = s->pocket;
        if (g->scene != s->scene) game_set_scene(g, s->scene);
        char path[512];
        snprintf(path, sizeof path, "%s/%s.png", out_dir, s->name);
        if (export_view(g, path)) written++;
    }
    g->pocket = false;
    game_set_scene(g, SCENE_SOLAR);
    return written;
}

int game_render_frames(Game* g, int cam, float dt, const char* out_dir) {
    select_camera(g, cam);
    if (!DirectoryExists(out_dir)) MakeDirectory(out_dir);
    int written = 0;
    for (float t = t_min(); t <= t_max(g); t += dt) {
        g->t = t;
        char path[512];
        snprintf(path, sizeof path, "%s/frame_%04d.png", out_dir, written);
        if (!export_view(g, path)) break;
        written++;
    }
    return written;
}
