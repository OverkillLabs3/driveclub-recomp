/* Car data for the telemetry output and the adaptive triggers, read every frame whatever the controller is.
 *
 * Each frame the game calls +0xd93790 (call site +0xd93044) once per local player to feed the steering wheel's force
 * feedback; for the player's own car it gets the car through the controller object. That call is redirected here
 * (tele_entry), the same chain is followed to the car (the code at +0xd937a4..+0xd93a09: controller manager
 * [[*(image+0x1911100)+0x970]+0xe0], its +0x48 and +0x80 give the controller, +0xd60700 the driver's object, whose
 * +0x350 returns the car's simulation: +0x8 its state, +0x20 its setup, whose +0x8 is the drivetrain; the driver's
 * +0x180 is the speed in m/s), and the original is called.
 */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define closesocket close
#endif

typedef ABI void (*tele_entry_fn)(void *, int, void *, int);
typedef ABI uintptr_t (*tele_obj1_fn)(uintptr_t);
typedef ABI uintptr_t (*tele_obj2_fn)(uintptr_t, int);
typedef ABI int (*tele_int_fn)(uintptr_t);
typedef ABI float (*tele_float_fn)(uintptr_t);

static struct { uintptr_t state, setup, drive; float speed; uint64_t us; } tele_car;   /* the last sample; us 0 = none */

static uintptr_t tele_rd(uintptr_t p, size_t off) { return p ? *(const uintptr_t *)(p + off) : 0; }
static uintptr_t tele_vt(uintptr_t obj, size_t off) { return tele_rd(tele_rd(obj, 0), off); }



/* ---- Telemetry out (UDP, the Forza "Dash" layout of Forza Motorsport 7, 311 bytes: SimHub, SimTools and the
 * Buttkicker software read it) and the DualSense's adaptive triggers. Both are off unless asked for.
 * What the game's car state gives (the same block the wheel force feedback reads): per wheel in the order right front,
 * left front, right rear, left rear: load (N) at +0xa50, lateral force +0xa60, longitudinal force +0xa70, slip ratio
 * +0xb30, slip angle +0xb50. The speed is the driver object's. */

static SOCKET tele_socket = INVALID_SOCKET;
static struct sockaddr_in tele_to;
static int tele_udp_on = -1;
static int tele_triggers_on = -1;

static void tele_put_f(uint8_t *p, size_t at, float v) { memcpy(p + at, &v, 4); }
static void tele_put_i(uint8_t *p, size_t at, int32_t v) { memcpy(p + at, &v, 4); }

/* ---- The car's pose: orientation, position and velocities ----
 * The car state above has no orientation. The camera targets have it: every camera's target is updated by +0xccd600
 * (`this` the target, its kind at +0x8: 1 a vehicle) and keeps the car body's world matrix at +0xd0 (rows of four
 * floats: the left, up and forward axes and the position in metres; world up is +y; see runtime_horizon_lock.inc),
 * the car's velocity at +0x120 and its angular velocity at +0x130 (runtime_camera_motion.inc) and what it is bound
 * to at +0x28. Every car has cameras, so the player's is picked by a link to the car the telemetry reads (its
 * binding, or a pointer in the binding) or else by its speed. The pick and the link are logged once. */
#define TELE_TARGETS 48
typedef struct { uintptr_t self, binding; float m[16], v[3], w[3]; uint64_t us; } tele_target_t;
static tele_target_t tele_targets[TELE_TARGETS];
#ifdef _WIN32
static SRWLOCK tele_target_lock = SRWLOCK_INIT;
static volatile LONG tele_pose_wanted;
#else
static volatile int tele_pose_wanted;   /* the car pose reads the game's camera targets in place: Windows only */
#endif

#ifdef _WIN32
static bool tele_safe_read(uintptr_t at, void *out, size_t n) {
    SIZE_T got = 0;
    return at >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), (const void *)at, out, n, &got) && got == n;
}

void tele_pose_tap(void *target) {
    if (!tele_pose_wanted || !target) return;
    const uint8_t *t = (const uint8_t *)target;
    uint32_t kind;
    if (!tele_safe_read((uintptr_t)t + 8, &kind, 4) || kind != 1) return;
    tele_target_t s;
    s.self = (uintptr_t)t;
    if (!tele_safe_read((uintptr_t)t + 0x28, &s.binding, 8) || !tele_safe_read((uintptr_t)t + 0xd0, s.m, 64) ||
        !tele_safe_read((uintptr_t)t + 0x120, s.v, 12) || !tele_safe_read((uintptr_t)t + 0x130, s.w, 12)) return;
    for (int i = 0; i < 16; ++i) if (!isfinite(s.m[i])) return;
    s.us = now_us();
    AcquireSRWLockExclusive(&tele_target_lock);
    int slot = 0;
    for (int i = 0; i < TELE_TARGETS; ++i) {
        if (tele_targets[i].self == s.self) { slot = i; break; }
        if (tele_targets[i].us < tele_targets[slot].us) slot = i;
    }
    tele_targets[slot] = s;
    ReleaseSRWLockExclusive(&tele_target_lock);
}

/* +0xccd600 hooked here when the camera patch (BB_CAMERA_PATCH=1) has not: its hook calls tele_pose_tap itself. */
typedef ABI void (*tele_target_update_fn)(void *, unsigned, float);
static tele_target_update_fn tele_target_update_original;
static ABI void tele_target_update(void *self, unsigned frame, float dt) {
    tele_target_update_original(self, frame, dt);
    tele_pose_tap(self);
}
static void tele_pose_install(void) {
    InterlockedExchange(&tele_pose_wanted, 1);
    static const unsigned char entry[16] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x53,0x48,0x81,0xec,0x88,0,0,0};
    unsigned char *at = (unsigned char *)(runtime_image_base + 0xccd600);
    if (at[0] == 0x48 && at[1] == 0xb8 && at[10] == 0xff && at[11] == 0xe0) {
        printf("Runtime: telemetry: car pose from the camera patch's target hook\n");
        return;
    }
    if (memcmp(at, entry, sizeof entry)) { printf("Runtime: telemetry: camera target code differs, no car pose\n"); return; }
    /* the 16 bytes of the entry, then back after them: movabs rax, resume; jmp rax (rax is free at the entry) */
    unsigned char *code = (unsigned char *)VirtualAlloc(NULL, 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!code) { printf("Runtime: telemetry: no car pose (no memory for the hook)\n"); return; }
    const uintptr_t resume = (uintptr_t)at + sizeof entry, target = (uintptr_t)tele_target_update;
    memcpy(code, entry, sizeof entry);
    code[16] = 0x48; code[17] = 0xb8; memcpy(code + 18, &resume, 8); code[26] = 0xff; code[27] = 0xe0;
    FlushInstructionCache(GetCurrentProcess(), code, 64);
    tele_target_update_original = (tele_target_update_fn)code;
    DWORD old;
    if (!VirtualProtect(at, sizeof entry, PAGE_EXECUTE_READWRITE, &old)) { printf("Runtime: telemetry: no car pose (not hooked)\n"); return; }
    unsigned char patch[16];
    patch[0] = 0x48; patch[1] = 0xb8; memcpy(patch + 2, &target, 8); patch[10] = 0xff; patch[11] = 0xe0;
    memset(patch + 12, 0x90, 4);
    memcpy(at, patch, sizeof patch);
    VirtualProtect(at, sizeof entry, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof entry);
    printf("Runtime: telemetry: car pose from the camera targets\n");
}

#else
#include <sys/uio.h>
/* A read of the game's memory that fails instead of faulting (the process reading itself). */
static bool tele_safe_read(uintptr_t at, void *out, size_t n) {
    struct iovec local = {out, n}, remote = {(void *)at, n};
    return at >= 0x10000 && process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)n;
}
void tele_pose_tap(void *target) { (void)target; }
static void tele_pose_install(void) {}
#endif

/* The player's car among the targets: linked to one of the telemetry car's objects, or else by speed. */
static struct { uintptr_t self; int link; int link_off; float pv[3]; uint64_t pus; bool have; } tele_pose_pick_state = {.self = 0, .link = -1, .link_off = -1};
#ifdef _WIN32
static bool tele_pose_pick(const uintptr_t objs[6], float speed, tele_target_t *out) {
    static const char *const names[6] = {"driver", "controller", "simulation", "state", "setup", "vehicle"};
    tele_target_t c[TELE_TARGETS];
    int n = 0;
    const uint64_t now = now_us();
    AcquireSRWLockShared(&tele_target_lock);
    for (int i = 0; i < TELE_TARGETS; ++i)
        if (tele_targets[i].self && now - tele_targets[i].us < 200000) c[n++] = tele_targets[i];
    ReleaseSRWLockShared(&tele_target_lock);
    if (!n) return false;
    /* a link found before: binding == object, or *(binding + off) == object */
    if (tele_pose_pick_state.link >= 0) {
        for (int i = 0; i < n; ++i) {
            uintptr_t p = c[i].binding;
            if (tele_pose_pick_state.link_off >= 0 && !tele_safe_read(c[i].binding + (uintptr_t)tele_pose_pick_state.link_off, &p, 8)) continue;
            if (p && p == objs[tele_pose_pick_state.link]) { *out = c[i]; return true; }
        }
    } else {
        for (int i = 0; i < n; ++i) {
            for (int k = 0; k < 6 && tele_pose_pick_state.link < 0; ++k)
                if (objs[k] && c[i].binding == objs[k]) { tele_pose_pick_state.link = k; tele_pose_pick_state.link_off = -1; }
            for (int off = 0; off < 0x400 && tele_pose_pick_state.link < 0; off += 8) {
                uintptr_t p;
                if (!tele_safe_read(c[i].binding + (uintptr_t)off, &p, 8) || !p) continue;
                for (int k = 0; k < 6; ++k)
                    if (objs[k] && p == objs[k]) { tele_pose_pick_state.link = k; tele_pose_pick_state.link_off = off; break; }
            }
            if (tele_pose_pick_state.link >= 0) {
                if (tele_pose_pick_state.link_off < 0)
                    printf("Runtime: telemetry: car pose linked: the target's binding is the car's %s\n", names[tele_pose_pick_state.link]);
                else
                    printf("Runtime: telemetry: car pose linked: the target's binding +0x%x is the car's %s\n", tele_pose_pick_state.link_off, names[tele_pose_pick_state.link]);
                *out = c[i];
                return true;
            }
        }
    }
    /* no link: the target moving at the car's speed; the one picked before while it still does */
    int match = -1, matches = 0;
    const float tol = fmaxf(0.5f, speed * 0.03f);
    for (int i = 0; i < n; ++i) {
        const float s = sqrtf(c[i].v[0] * c[i].v[0] + c[i].v[1] * c[i].v[1] + c[i].v[2] * c[i].v[2]);
        if (fabsf(s - speed) > tol) continue;
        if (c[i].self == tele_pose_pick_state.self) { *out = c[i]; return true; }
        match = i; ++matches;
    }
    if (matches == 1 || n == 1) {
        if (n == 1) match = 0;
        if (tele_pose_pick_state.self != c[match].self) {
            static int logged;
            if (logged++ < 5) printf("Runtime: telemetry: car pose picked by speed (%d car targets, no link found)\n", n);
        }
        tele_pose_pick_state.self = c[match].self;
        *out = c[match];
        return true;
    }
    return false;
}

#else
static bool tele_pose_pick(const uintptr_t objs[6], float speed, tele_target_t *out) { (void)objs; (void)speed; (void)out; return false; }
#endif

static bool tele_udp_init(void) {
    const char *spec = getenv("BB_TELEMETRY");
    if (!spec || !*spec || *spec == '0') return false;
    char host[64] = "127.0.0.1";
    int port = 5300;   /* a port SimHub's Forza option can listen on; BB_TELEMETRY=host:port */
    if (strchr(spec, ':')) {
        const char *colon = strrchr(spec, ':');
        const size_t n = (size_t)(colon - spec) < sizeof host - 1 ? (size_t)(colon - spec) : sizeof host - 1;
        memcpy(host, spec, n);
        host[n] = 0;
        port = atoi(colon + 1);
    } else if (spec[0] != '1' || spec[1]) {
        snprintf(host, sizeof host, "%s", spec);
    }
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
#endif
    tele_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (tele_socket == INVALID_SOCKET) return false;
    memset(&tele_to, 0, sizeof tele_to);
    tele_to.sin_family = AF_INET;
    tele_to.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &tele_to.sin_addr) != 1) {
        printf("Runtime: telemetry: '%s' is not an IPv4 address\n", host);
        closesocket(tele_socket);
        tele_socket = INVALID_SOCKET;
        return false;
    }
    printf("Runtime: telemetry out to %s:%d (Forza Dash layout, 60 Hz)\n", host, port);
    return true;
}

/* On a Ferrari 458: the engine speed (rpm, 800 at idle) is a float at +0xc of the car's
 * state, the gear an int at +0xf8 (1 and up forward, -1 reverse); the drivetrain has the rev limiter at +0xc and the
 * highest engine speed at +0x40. */
static struct { float rpm, max_rpm, limiter; int gear; } tele_engine;

/* The pose fields of the Dash packet from the car's target: Forza's car axes are x right, y up, z forward; angles in
 * radians, signed as motion software expects Forza's (checked on a motion rig): yaw positive from world +z towards
 * -x, pitch positive nose down, roll positive left side down. */
static void tele_put_pose(uint8_t *p, const tele_target_t *t, float speed) {
    float l[3] = {t->m[0], t->m[1], t->m[2]}, u[3] = {t->m[4], t->m[5], t->m[6]}, f[3] = {t->m[8], t->m[9], t->m[10]};
    float *axes[3] = {l, u, f};
    for (int a = 0; a < 3; ++a) {
        const float n = sqrtf(axes[a][0] * axes[a][0] + axes[a][1] * axes[a][1] + axes[a][2] * axes[a][2]);
        if (n < 1e-6f) return;
        for (int k = 0; k < 3; ++k) axes[a][k] /= n;
    }
    const float r[3] = {-l[0], -l[1], -l[2]};
#define TELE_DOT(a, b) ((a)[0] * (b)[0] + (a)[1] * (b)[1] + (a)[2] * (b)[2])
    const float yaw = -atan2f(f[0], f[2]);
    const float pitch = -asinf(f[1] > 1.0f ? 1.0f : f[1] < -1.0f ? -1.0f : f[1]);
    const float roll = -atan2f(l[1], u[1]);
    const float vx = TELE_DOT(t->v, r), vy = TELE_DOT(t->v, u), vz = TELE_DOT(t->v, f);
    const float wx = TELE_DOT(t->w, r), wy = TELE_DOT(t->w, u), wz = TELE_DOT(t->w, f);
    /* vertical acceleration: the change of the velocity along the car's up axis between two samples */
    static float accel_y;
    if (tele_pose_pick_state.have && t->us > tele_pose_pick_state.pus && t->us - tele_pose_pick_state.pus < 200000) {
        const float dt = (float)(t->us - tele_pose_pick_state.pus) * 1e-6f;
        const float dv[3] = {t->v[0] - tele_pose_pick_state.pv[0], t->v[1] - tele_pose_pick_state.pv[1], t->v[2] - tele_pose_pick_state.pv[2]};
        accel_y = TELE_DOT(dv, u) / dt;
    }
    if (t->us != tele_pose_pick_state.pus) {
        memcpy(tele_pose_pick_state.pv, t->v, 12);
        tele_pose_pick_state.pus = t->us;
        tele_pose_pick_state.have = true;
    }
#undef TELE_DOT
    tele_put_f(p, 24, accel_y);                           /* AccelerationY */
    tele_put_f(p, 32, vx);                                /* VelocityX */
    tele_put_f(p, 36, vy);                                /* VelocityY */
    tele_put_f(p, 40, vz);                                /* VelocityZ: signed, backwards negative */
    tele_put_f(p, 44, wx);                                /* AngularVelocityX: pitch */
    tele_put_f(p, 48, wy);                                /* AngularVelocityY: yaw */
    tele_put_f(p, 52, wz);                                /* AngularVelocityZ: roll */
    tele_put_f(p, 56, yaw);                               /* Yaw */
    tele_put_f(p, 60, pitch);                             /* Pitch */
    tele_put_f(p, 64, roll);                              /* Roll */
    tele_put_f(p, 232, t->m[12]);                         /* PositionX */
    tele_put_f(p, 236, t->m[13]);                         /* PositionY */
    tele_put_f(p, 240, t->m[14]);                         /* PositionZ */
    static int logged;
    if (logged < 3 && speed > 5.0f) {
        ++logged;
        printf("Runtime: telemetry: car pose: speed %.2f, target |v| %.2f, along the car %.2f %.2f %.2f; yaw %.1f pitch %.1f roll %.1f deg; up %.3f %.3f %.3f\n",
               speed, sqrtf(t->v[0] * t->v[0] + t->v[1] * t->v[1] + t->v[2] * t->v[2]), vx, vy, vz,
               yaw * 57.2958f, pitch * 57.2958f, roll * 57.2958f, u[0], u[1], u[2]);
    }
}

static void tele_send_dash(const uint8_t *state, float speed, const tele_target_t *pose) {
    static uint64_t last_us;
    const uint64_t now = now_us();
    if (now - last_us < 16000) return;   /* about 60 packets a second */
    last_us = now;
    const float *load = (const float *)(state + 0xa50), *lat = (const float *)(state + 0xa60),
                *lon = (const float *)(state + 0xa70), *ratio = (const float *)(state + 0xb30),
                *angle = (const float *)(state + 0xb50);
    /* Forza's wheel order is front left, front right, rear left, rear right. */
    static const int order[4] = {1, 0, 3, 2};
    uint8_t p[311];
    memset(p, 0, sizeof p);
    tele_put_i(p, 0, 1);                                  /* IsRaceOn */
    tele_put_i(p, 4, (int32_t)(now / 1000));              /* TimestampMS */
    float weight = 0.0f, sum_lat = 0.0f, sum_lon = 0.0f;
    for (int i = 0; i < 4; ++i) { weight += load[i]; sum_lat += lat[i]; sum_lon += lon[i]; }
    const float mass = weight > 1000.0f ? weight / 9.81f : 1000.0f;
    tele_put_f(p, 20, -sum_lat / mass);                   /* AccelerationX: to the right */
    tele_put_f(p, 28, sum_lon / mass);                    /* AccelerationZ: forward */
    tele_put_f(p, 40, speed);                             /* VelocityZ */
    tele_put_f(p, 8, tele_engine.max_rpm);                /* EngineMaxRpm */
    tele_put_f(p, 12, 800.0f);                            /* EngineIdleRpm */
    tele_put_f(p, 16, tele_engine.rpm);                   /* CurrentEngineRpm */
    for (int i = 0; i < 4; ++i) {
        const int w = order[i];
        const float norm = weight > 1.0f ? load[w] / (weight * 0.5f) : 0.5f;
        tele_put_f(p, 68 + 4 * (size_t)i, norm > 1.0f ? 1.0f : norm);   /* NormalizedSuspensionTravel */
        tele_put_f(p, 84 + 4 * (size_t)i, ratio[w]);                     /* TireSlipRatio */
        tele_put_f(p, 164 + 4 * (size_t)i, angle[w]);                    /* TireSlipAngle */
        const float combined = sqrtf(ratio[w] * ratio[w] + angle[w] * angle[w]);
        tele_put_f(p, 180 + 4 * (size_t)i, combined);                    /* TireCombinedSlip */
    }
    tele_put_i(p, 212, 1);                                /* CarOrdinal */
    tele_put_f(p, 244, speed);                            /* Speed (m/s) */
    p[303] = pad_last_read.r2;                            /* Accel */
    p[304] = pad_last_read.l2;                            /* Brake */
    p[308] = (uint8_t)(int8_t)((int)pad_last_read.left_x - 128);   /* Steer */
    p[307] = (uint8_t)(tele_engine.gear < 0 ? 0 : tele_engine.gear);   /* Gear: 0 is reverse */
    if (pose) tele_put_pose(p, pose, speed);
    sendto(tele_socket, (const char *)p, (int)sizeof p, 0, (const struct sockaddr *)&tele_to, (int)sizeof tele_to);
}

/* Adaptive triggers on DualSense (BB_ADAPTIVE_TRIGGERS=1) and impulse triggers on Xbox (BB_IMPULSE_TRIGGERS=1
 * or BB_ADAPTIVE_TRIGGERS=1):
 * - DualSense: brake firms up and pulses when a front wheel locks, throttle vibrates when rear wheels spin,
 *   resistance walls simulate gear shifts and rev limiter. SDL3 passes the raw output report through.
 * - Xbox One / Series: left impulse trigger vibrates on front lockup / ABS and downshifts, right impulse
 *   trigger vibrates on drive wheel slip, upshifts, and the engine rev limiter. */
static void tele_trigger_zones(uint8_t *effect, uint8_t mode, int first_zone, int strength, int frequency) {
    uint32_t zones = 0, force = 0;
    for (int z = first_zone; z < 10; ++z) {
        zones |= 1u << z;
        force |= (uint32_t)((strength - 1) & 7) << (3 * z);
    }
    effect[0] = mode;
    effect[1] = (uint8_t)(zones & 0xff);
    effect[2] = (uint8_t)(zones >> 8);
    memcpy(effect + 3, &force, 4);
    effect[9] = (uint8_t)frequency;
}

static void tele_triggers(const uint8_t *state, float speed) {
    static uint64_t last_us, kick_until, kick_started;
    static uint8_t last[47];
    static uint16_t last_left_rumble = 0, last_right_rumble = 0;
    static SDL_Gamepad *last_g = NULL;
    static int last_gear = 0, kick_strength = 0, kick_right = 0, kick_left = 0;
    const uint64_t now = now_us();
    /* A gear change is felt at once, not at the next report. */
    const int gear = tele_engine.gear;
    if (last_gear != 0 && gear != last_gear && gear != 0) {
        const bool up = gear > last_gear && gear > 1;
        kick_started = now;
        kick_until = now + 90000;
        kick_strength = up ? 8 : 5;
        kick_right = 1;
        kick_left = up ? 0 : 1;
    }
    last_gear = gear;
    if (now - last_us < 20000 && now > kick_until) return;   /* the report goes out at most about 50 times a second */
    last_us = now;
    SDL_Gamepad *g = gamepad;
    if (!g) {
        if (last_g && (last_left_rumble || last_right_rumble)) {
            SDL_RumbleGamepadTriggers(last_g, 0, 0, 0);
            last_left_rumble = 0;
            last_right_rumble = 0;
        }
        last_g = NULL;
        return;
    }
    if (g != last_g) {
        if (last_g && (last_left_rumble || last_right_rumble)) {
            SDL_RumbleGamepadTriggers(last_g, 0, 0, 0);
        }
        last_g = g;
        last_left_rumble = 0;
        last_right_rumble = 0;
    }
    const SDL_GamepadType type = SDL_GetGamepadType(g);

    /* The event/menu screens can keep the car simulating in the background after the race is done.
     * In that case, the driver is no longer actively holding the throttle/brake inputs, so the trigger outputs
     * must be cleared instantly rather than continued from stale telemetry. */
    const bool active_input = pad_last_read.l2 > 8 || pad_last_read.r2 > 8;
    if (!active_input) {
        memset(last, 0, sizeof last);
        last_left_rumble = 0;
        last_right_rumble = 0;
        if (type == SDL_GAMEPAD_TYPE_PS5) {
            uint8_t report[47];
            memset(report, 0, sizeof report);
            report[0] = 0x04 | 0x08;
            if (memcmp(report, last, sizeof report) != 0) {
                memcpy(last, report, sizeof report);
                SDL_SendGamepadEffect(g, report, (int)sizeof report);
            }
        } else {
            SDL_RumbleGamepadTriggers(g, 0, 0, 0);
        }
        return;
    }

    if (type == SDL_GAMEPAD_TYPE_PS5) {
        const float *ratio = (const float *)(state + 0xb30);
        const float front = fminf(ratio[0], ratio[1]);   /* most negative: a locking front wheel */
        const float rear = fmaxf(fabsf(ratio[2]), fabsf(ratio[3]));
        const bool moving = speed > 8.0f;   /* slip ratios jump about at walking pace: no rattle from a standstill */
        uint8_t report[47];
        memset(report, 0, sizeof report);
        report[0] = 0x04 | 0x08;   /* the right and the left trigger effect */
        uint8_t *right = report + 10, *left = report + 21;
        if (now < kick_until && kick_right) {
            tele_trigger_zones(right, 0x21, 0, 8, 0);                /* a wall through the whole travel: the shift pushes the trigger back */
        } else if (tele_engine.limiter > 1000.0f && tele_engine.rpm >= tele_engine.limiter * 0.985f &&
                   pad_last_read.r2 > 80) {
            tele_trigger_zones(right, 0x26, 2, 4, 45);               /* the engine on its rev limiter */
        } else if (moving && rear > 0.3f && pad_last_read.r2 > 80) {
            const int strength = rear > 0.7f ? 7 : rear > 0.5f ? 5 : 3;
            tele_trigger_zones(right, 0x26, 2, strength, 30);        /* a rear wheel spinning */
        } else {
            tele_trigger_zones(right, 0x21, 3, 2, 0);                /* a light, even resistance */
        }
        if (now < kick_until && kick_left) {
            tele_trigger_zones(left, 0x21, 0, kick_strength, 0);     /* a downshift pushes the brake side too */
        } else if (moving && front < -0.3f && pad_last_read.l2 > 80) {
            tele_trigger_zones(left, 0x26, 2, 6, 20);                /* a front wheel locking */
        } else {
            tele_trigger_zones(left, 0x21, 2, 4, 0);                 /* a firmer brake pedal */
        }
        (void)kick_started;
        if (memcmp(report, last, sizeof report) == 0) return;
        memcpy(last, report, sizeof report);
        SDL_SendGamepadEffect(g, report, (int)sizeof report);
        return;
    }

    const char *name = SDL_GetGamepadName(g);
    const bool has_trigger_rumble = (type == SDL_GAMEPAD_TYPE_XBOXONE) ||
        SDL_GetBooleanProperty(SDL_GetGamepadProperties(g), SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false) ||
        (name && (strstr(name, "Xbox One") || strstr(name, "Xbox Series") || strstr(name, "Xbox Elite")));

    if (has_trigger_rumble) {
        static bool xbox_logged;
        if (!xbox_logged) {
            xbox_logged = true;
            printf("Runtime: Xbox impulse triggers active on %s\n", name ? name : "controller");
        }
        const float *ratio = (const float *)(state + 0xb30);
        const float front = fminf(ratio[0], ratio[1]);   /* most negative: a locking front wheel */
        const float rear = fmaxf(ratio[2], ratio[3]);    /* positive drive slip on rear wheels */
        const float front_drive = fmaxf(ratio[0], ratio[1]); /* positive drive slip on front wheels */
        const float drive_slip = fmaxf(rear, front_drive);
        const bool moving = speed > 5.0f;
        uint16_t left_rumble = 0, right_rumble = 0;

        /* Left trigger (LT): Brake lockup / ABS and downshift kicks */
        if (moving && front < -0.20f && pad_last_read.l2 > 40) {
            float slip = (-front - 0.20f) / 0.50f;
            if (slip > 1.0f) slip = 1.0f;
            left_rumble = (uint16_t)(16000 + slip * 48000.0f);
        }
        if (now < kick_until && kick_left) {
            uint16_t kick = (uint16_t)(kick_strength * 65535 / 8);
            if (kick > left_rumble) left_rumble = kick;
        }

        /* Right trigger (RT): Wheel spin, rev limiter, and gear shift kicks */
        if (moving && drive_slip > 0.20f && pad_last_read.r2 > 40) {
            float slip = (drive_slip - 0.20f) / 0.50f;
            if (slip > 1.0f) slip = 1.0f;
            right_rumble = (uint16_t)(16000 + slip * 48000.0f);
        }
        if (tele_engine.limiter > 1000.0f && tele_engine.rpm >= tele_engine.limiter * 0.985f &&
            pad_last_read.r2 > 40) {
            if (right_rumble < 55000) right_rumble = 55000;
        }
        if (now < kick_until && kick_right) {
            uint16_t kick = (uint16_t)(kick_strength * 65535 / 8);
            if (kick > right_rumble) right_rumble = kick;
        }

        if (left_rumble == 0 && right_rumble == 0 && last_left_rumble == 0 && last_right_rumble == 0) {
            return;
        }

        SDL_RumbleGamepadTriggers(g, left_rumble, right_rumble, (left_rumble || right_rumble) ? 60 : 0);
        last_left_rumble = left_rumble;
        last_right_rumble = right_rumble;
    }
}

/* Called for every frame the player's car was found. */
static void tele_publish(const uint8_t *state, float speed, const tele_target_t *pose) {
    if (tele_udp_on < 0) tele_udp_on = tele_udp_init();
    if (tele_triggers_on < 0) {
        const char *e = getenv("BB_ADAPTIVE_TRIGGERS");
        const char *xb = getenv("BB_IMPULSE_TRIGGERS");
        tele_triggers_on = (e && *e && *e != '0') || (xb && *xb && *xb != '0');
        if (tele_triggers_on) printf("Runtime: adaptive & impulse triggers on (DualSense / Xbox)\n");
    }
    if (tele_udp_on) tele_send_dash(state, speed, pose);
    if (tele_triggers_on) {
        tele_triggers(state, speed);
        hap_feed(state, speed, tele_engine.rpm, tele_engine.limiter, tele_engine.gear, pad_last_read.r2 * (1.0f / 255.0f), pad_last_read.l2 * (1.0f / 255.0f));
    }
}

/* Whether the car hook is wanted at all: otherwise it is not installed and the game runs as without it. */
static bool tele_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) {
        const char *a = getenv("BB_TELEMETRY"), *b = getenv("BB_ADAPTIVE_TRIGGERS"), *c = getenv("BB_IMPULSE_TRIGGERS");
        wanted = (a && *a && *a != '0') || (b && *b && *b != '0') || (c && *c && *c != '0');
    }
    return wanted;
}

/* BB_TELEMETRY_PROBE=1: for finding a race-over flag. Ten times a second the first 0x1000 bytes of the driver,
 * controller, simulation and the pose target's binding are read; a byte that held one small value (0..16) for 1 s
 * and changes to another small value is logged with the time and the speed, and so is every change of the
 * controller's +0xd0. A heartbeat every 5 s gives the timeline. Drive a race to the results screen and compare the
 * times with when the line was crossed. */
static void tele_probe(const uintptr_t objs[4], float speed) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("BB_TELEMETRY_PROBE");
        on = e && *e && *e != '0';
        if (on) printf("Runtime: telemetry probe on (BB_TELEMETRY_PROBE)\n");
    }
    if (!on) return;
    static const char *const names[4] = {"driver", "controller", "simulation", "binding"};
    enum { N = 0x1000 };
    static uintptr_t base[4];
    static uint8_t last[4][N];
    static uint64_t since[4][N], next, beat, t0;
    static uint32_t last_d0;
    const uint64_t now = now_us();
    if (!t0) t0 = now;
    if (now < next) return;
    next = now + 100000;
    if (now >= beat) {
        beat = now + 5000000;
        printf("Runtime: telemetry probe: %.1f s heartbeat speed %.1f rpm %.0f gear %d throttle %u brake %u\n", (now - t0) / 1e6,
               speed, tele_engine.rpm, tele_engine.gear, pad_last_read.r2, pad_last_read.l2);
    }
    for (int o = 0; o < 4; ++o) {
        static uint8_t cur[N];
        if (!objs[o] || !tele_safe_read(objs[o], cur, N)) continue;
        if (base[o] != objs[o]) {
            printf("Runtime: telemetry probe: %.1f s %s object %016llx\n", (now - t0) / 1e6, names[o], (unsigned long long)objs[o]);
            base[o] = objs[o];
            memcpy(last[o], cur, N);
            for (int i = 0; i < N; ++i) since[o][i] = now;
            if (o == 1) memcpy(&last_d0, cur + 0xd0, 4);
            continue;
        }
        if (o == 1) {
            uint32_t d0; memcpy(&d0, cur + 0xd0, 4);
            if (d0 != last_d0) printf("Runtime: telemetry probe: %.1f s speed %.1f controller +0x0d0 dword %u -> %u\n", (now - t0) / 1e6, speed, last_d0, d0);
            last_d0 = d0;
        }
        for (int i = 0; i < N; ++i) {
            if (cur[i] == last[o][i]) continue;
            if (last[o][i] <= 16 && cur[i] <= 16 && now - since[o][i] >= 1000000)
                printf("Runtime: telemetry probe: %.1f s speed %.1f %s +0x%03x byte %u -> %u (held %.1f s)\n", (now - t0) / 1e6, speed,
                       names[o], i, last[o][i], cur[i], (now - since[o][i]) / 1e6);
            last[o][i] = cur[i];
            since[o][i] = now;
        }
    }
}

/* One frame, for the local player `index`. Anything missing on the way means no car is driven. */
static void tele_sample(int index) {
    static int stage_logged=-1;
    int stage=0;
    const uintptr_t base=runtime_image_base;
    uintptr_t iface=0, driver=0, controller=0;
    do {
        const uintptr_t manager=tele_rd(tele_rd(tele_rd(base+0x1911100,0),0x970),0xe0);
        if (!manager) break;
        stage=1;
        const uintptr_t slot=((tele_obj2_fn)tele_vt(manager,0x48))(manager,index);
        if (!slot) break;
        stage=2;
        controller=((tele_obj1_fn)tele_vt(slot,0x80))(slot);
        if (!controller) break;
        stage=3;
        driver=((tele_obj1_fn)(base+0xd60700))(controller);
        if (!driver) break;
        stage=4;
        if (((tele_int_fn)tele_vt(controller,0xa8))(controller)!=3) break;   /* not driving */
        stage=5;
        iface=((tele_obj1_fn)tele_vt(driver,0x350))(driver);
        if (!iface) break;
        stage=6;
    } while (0);
    if (stage!=stage_logged) {   /* where the chain stops, when it changes: no car, or the game's code is not what was read */
        stage_logged=stage;
        printf("Runtime: telemetry: car chain stage %d%s\n",stage,stage==6 ? " (car found)" : "");
    }
    if (stage<6) { tele_car.us=0; return; }
    const uintptr_t state=tele_rd(iface,0x8), setup=tele_rd(iface,0x20), drive=tele_rd(setup,0x8);
    if (!state || !setup || !drive) { tele_car.us=0; return; }
    const float speed=((tele_float_fn)tele_vt(driver,0x180))(driver);
    tele_car.state=state; tele_car.setup=setup; tele_car.drive=drive; tele_car.speed=speed;
    tele_car.us=now_us();
    tele_engine.rpm=*(const float *)(state+0xc); tele_engine.gear=*(const int32_t *)(state+0xf8);
    tele_engine.max_rpm=*(const float *)(drive+0x40); tele_engine.limiter=*(const float *)(drive+0x0c);
    tele_target_t pose;
    const uintptr_t objs[6]={driver,controller,iface,state,setup,drive};
    const bool have_pose=tele_pose_wanted && tele_pose_pick(objs,speed,&pose);
    const uintptr_t probe_objs[4]={driver,controller,iface,have_pose ? pose.binding : 0};
    tele_probe(probe_objs,speed);
    tele_publish((const uint8_t *)state,speed,have_pose ? &pose : NULL);
}

static ABI void tele_entry(void *a, int type, void *b, int index) {
    if (index==0) tele_sample(index);
    ((tele_entry_fn)(runtime_image_base+0xd93790))(a,type,b,index);
}

/* A stub within reach of the call: memory allocated near the image, or else the padding after a function in it (it
 * holds the 12 bytes of the stub; never executed otherwise). */
#ifdef _WIN32
static unsigned char *tele_alloc_at(uintptr_t at) {
    return (unsigned char *)VirtualAlloc((void *)at,64,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
}
static bool tele_make_writable(unsigned char *p, size_t size) {
    DWORD old;
    return VirtualProtect(p,size,PAGE_EXECUTE_READWRITE,&old)!=0;
}
#else
static unsigned char *tele_alloc_at(uintptr_t at) {
    void *p=mmap((void *)at,0x10000,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
    if (p==MAP_FAILED) return NULL;
    if ((uintptr_t)p!=at) { munmap(p,0x10000); return NULL; }
    return (unsigned char *)p;
}
static bool tele_make_writable(unsigned char *p, size_t size) {
    const uintptr_t page=(uintptr_t)sysconf(_SC_PAGESIZE);
    const uintptr_t start=(uintptr_t)p&~(page-1), end=((uintptr_t)p+size+page-1)&~(page-1);
    return mprotect((void *)start,end-start,PROT_READ|PROT_WRITE|PROT_EXEC)==0;
}
#endif

static unsigned char *tele_stub_place(unsigned char *where) {
    for (uintptr_t at=((uintptr_t)where&~(uintptr_t)0xffff)-0x10000; at>0x10000 && (uintptr_t)where-at<0x70000000; at-=0x10000) {
        unsigned char *p=tele_alloc_at(at);
        if (p) return p;
    }
    for (uintptr_t at=((uintptr_t)where&~(uintptr_t)0xffff)+0x4000000; at<(uintptr_t)where+0x70000000; at+=0x10000) {
        unsigned char *p=tele_alloc_at(at);
        if (p) return p;
    }
    for (unsigned char *p=where-0x100000; p<where+0x100000; ++p) {
        if (p[-1]!=0xc3) continue;
        uintptr_t q=((uintptr_t)p+15)&~(uintptr_t)15;
        if (q-(uintptr_t)p<12) continue;
        bool pad=true;
        for (unsigned char *b=p; b<(unsigned char *)q; ++b)
            if (*b!=0x66 && *b!=0x2e && *b!=0x0f && *b!=0x1f && *b!=0x84 && *b!=0x00 && *b!=0x90 && *b!=0x44 && *b!=0x40 && *b!=0x80 && *b!=0xcc) { pad=false; break; }
        if (!pad) continue;
        if (tele_make_writable(p,12)) return p;
    }
    return NULL;
}

/* Redirect the call at +0xd93044 to tele_entry through a stub within reach of it (a call has a 32-bit offset). */
static void tele_install(void) {
    static bool done;
    if (done || !runtime_image_base) return;
    done=true;
    unsigned char *call=(unsigned char *)(runtime_image_base+0xd93044);
    int32_t rel; memcpy(&rel,call+1,4);
    if (call[0]!=0xe8 || (uintptr_t)(call+5+rel)!=runtime_image_base+0xd93790) {
        printf("Runtime: telemetry: the game's code differs, not hooked\n");
        return;
    }
    unsigned char *stub=tele_stub_place(call);
    if (!stub) { printf("Runtime: telemetry: no room for the stub near the game's code, not hooked\n"); return; }
    const uint64_t target=(uint64_t)(uintptr_t)tele_entry;
    stub[0]=0x48; stub[1]=0xb8; memcpy(stub+2,&target,8);   /* movabs rax, tele_entry */
    stub[10]=0xff; stub[11]=0xe0;                            /* jmp rax */
    const int64_t off=(int64_t)((uintptr_t)stub-(uintptr_t)(call+5));
    const int32_t newrel=(int32_t)off;
#ifdef _WIN32
    DWORD old;
    if (off!=(int32_t)off || !VirtualProtect(call,5,PAGE_EXECUTE_READWRITE,&old)) { printf("Runtime: telemetry: not hooked\n"); return; }
    memcpy(call+1,&newrel,4);
    VirtualProtect(call,5,old,&old);
    FlushInstructionCache(GetCurrentProcess(),call,5);
#else
    const uintptr_t page=(uintptr_t)sysconf(_SC_PAGESIZE);
    void *start=(void *)((uintptr_t)call&~(page-1));
    const size_t span=(((uintptr_t)call+5+page-1)&~(page-1))-(uintptr_t)start;
    if (off!=(int32_t)off || mprotect(start,span,PROT_READ|PROT_WRITE|PROT_EXEC)) { printf("Runtime: telemetry: not hooked\n"); return; }
    memcpy(call+1,&newrel,4);
    mprotect(start,span,PROT_READ|PROT_EXEC);
    __builtin___clear_cache((char *)stub,(char *)stub+12);
    __builtin___clear_cache((char *)call,(char *)call+5);
#endif
    printf("Runtime: telemetry: reading the player's car every frame\n");
    const char *udp=getenv("BB_TELEMETRY");
    if (udp && *udp && *udp!='0') tele_pose_install();   /* the pose only goes out in the UDP packet */
}
