// (ps5) The part of SDL3 the runtime calls (input/input.c, input/input_sdl.c, input/switch2.c, audio/audio_mixer.c,
// ui/menu/settings_tabs.cpp), on the console's own services, so those files build unchanged: the gamepads are the
// signed-in users' DualSense controllers (scePad), the sound is the system user's main port (sceAudioOut), the display
// mode is gfx_window_ps5.c's. Player 0 is the user who started the title, a newly signed-in user's controller takes the next player (a
// scan about once a second), and the sound is 256-frame grains of 48 kHz stereo 16-bit.
// No keyboard, mouse, virtual joysticks, sensors or events on the console here: those calls answer "none".
// SPDX-License-Identifier: GPL-3.0-or-later
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <SDL3/SDL.h>

#include "platform.h"

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // core/base (log)
int gfx_window_shape(int *w, int *h);                                      // gfx_window_ps5.c

int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);
struct ps5_user_list { int32_t user_id[4]; };
int sceUserServiceGetLoginUserIdList(struct ps5_user_list *list);
int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t port_type, int32_t index, const void *params);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadRead(int32_t handle, void *samples, int32_t capacity);
int scePadClose(int32_t handle);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int scePadSetVibration(int32_t handle, const void *vibration);
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t grain, uint32_t rate, uint32_t format);
int sceAudioOutOutput(int32_t port, const void *samples);
int sceAudioOutClose(int32_t port);

const char *SDL_GetError(void) { return "not available on the console"; }
void SDL_free(void *mem) { free(mem); }
bool SDL_Init(SDL_InitFlags flags) { return SDL_InitSubSystem(flags); }
void SDL_QuitSubSystem(SDL_InitFlags flags) { (void)flags; }
bool SDL_PushEvent(SDL_Event *event) { return (void)event, false; }
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode scancode, SDL_Keymod modstate, bool key_event) {
    return (void)scancode, (void)modstate, (void)key_event, SDLK_UNKNOWN;
}
SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *desc) { return (void)desc, 0; }

// ---- the display (the menu's resolution rows)
SDL_DisplayID SDL_GetPrimaryDisplay(void) { return 1; }

const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID id) {
    static SDL_DisplayMode m;
    int w, h;
    if (id != 1 || !gfx_window_shape(&w, &h)) return NULL;
    m = (SDL_DisplayMode){.displayID = 1, .format = SDL_PIXELFORMAT_XRGB8888, .w = w, .h = h, .pixel_density = 1.0f,
                          .refresh_rate = 59.94f, .refresh_rate_numerator = 60000, .refresh_rate_denominator = 1001};
    return &m;
}

// ---- the pads. A sample as the console writes it (120 bytes, the layout PS5_vkQuake and ProsperoLight read).
struct pad_sample {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y, l2, r2;
    uint8_t reserved[66];
    int32_t connected;
    uint64_t timestamp_us;
    uint8_t extension[16];
    uint8_t connected_count;
    uint8_t remaining[15];
};
_Static_assert(sizeof(struct pad_sample) == 120, "the console's pad samples are 120 bytes");
_Static_assert(offsetof(struct pad_sample, connected) == 0x4c, "connection state sits at 0x4c");

enum {   // the console's button bits
    PB_L3 = 0x000002, PB_R3 = 0x000004, PB_OPTIONS = 0x000008, PB_UP = 0x000010, PB_RIGHT = 0x000020,
    PB_DOWN = 0x000040, PB_LEFT = 0x000080, PB_L2 = 0x000100, PB_R2 = 0x000200, PB_L1 = 0x000400, PB_R1 = 0x000800,
    PB_TRIANGLE = 0x001000, PB_CIRCLE = 0x002000, PB_CROSS = 0x004000, PB_SQUARE = 0x008000,
    PB_TOUCH_PAD = 0x100000, PB_INTERCEPTED = 0x80000000u,   // the shell has the pad (home screen, a system dialog)
};
#define PAD_PLAYERS 4
#define PAD_VIBRATION_COMPATIBLE 2   // two motors, as PS5_vkQuake and ProsperoLight drive them

struct SDL_Gamepad { int player; };
typedef struct { int32_t user, handle; int connected; struct pad_sample last; } Player;
static Player players[PAD_PLAYERS];
static struct SDL_Gamepad gamepads[PAD_PLAYERS] = {{0}, {1}, {2}, {3}};
static int pad_service;
static uint64_t next_scan_ns;
static PlatMutex pad_lock = PLAT_MUTEX_INIT;

static void player_rest(Player *p) {
    memset(p, 0, sizeof *p);
    p->user = p->handle = -1;
    p->last.left_x = p->last.left_y = p->last.right_x = p->last.right_y = 128;
}

static int player_open(int i, int32_t user, int attempts) {   // pad_lock held
    Player *p = &players[i];
    player_rest(p);
    int32_t h = -1;
    for (int a = 0; a < attempts && h < 0; a++) {   // a title can start before the pad service has the device
        h = scePadOpen(user, 0, 0, NULL);
        if (h < 0 && a + 1 < attempts) usleep(100000);
    }
    if (h < 0) h = scePadGetHandle(user, 0, 0);   // a handle this process already holds for the user
    if (h < 0) return 0;
    p->user = user, p->handle = h;
    rt_log("input: player %d is user %d's controller (rumble mode %d)", i + 1, (int)user,
           scePadSetVibrationMode(h, PAD_VIBRATION_COMPATIBLE));
    return 1;
}

static void scan(void) {   // pad_lock held: players whose user signed out let go, new users' controllers taken
    struct ps5_user_list list = {{-1, -1, -1, -1}};
    if (sceUserServiceGetLoginUserIdList(&list) < 0) return;
    for (int i = 1; i < PAD_PLAYERS; i++) {
        if (players[i].handle < 0) continue;
        int in = 0;
        for (int k = 0; k < 4; k++) in |= list.user_id[k] >= 0 && list.user_id[k] == players[i].user;
        if (!in) scePadClose(players[i].handle), player_rest(&players[i]);
    }
    for (int k = 0; k < 4; k++) {
        int32_t user = list.user_id[k];
        int known = user < 0;
        for (int i = 0; i < PAD_PLAYERS && !known; i++) known = players[i].handle >= 0 && players[i].user == user;
        for (int i = 0; i < PAD_PLAYERS && !known; i++)
            if (players[i].handle < 0) {
                player_open(i, user, 1);
                break;
            }
    }
}

static void pads_open(void) {   // pad_lock held, once
    for (int i = 0; i < PAD_PLAYERS; i++) player_rest(&players[i]);
    sceUserServiceInitialize(NULL);
    int32_t user = -1;
    if (sceUserServiceGetInitialUser(&user) < 0 || scePadInit() < 0) {
        rt_log("input: no user or no pad service on the console");
        return;
    }
    pad_service = 1;
    player_open(0, user, 10);
    scan();
    next_scan_ns = plat_now_ns() + 1000000000u;
}

// ---- the sound: a thread that asks the mixer's callback for each grain and hands it to the port
#define AUDIO_GRAIN 256
#define AUDIO_RATE 48000
#define AUDIO_ALREADY_INITIALISED ((int)0x8026000e)

struct SDL_AudioStream {
    SDL_AudioStreamCallback pull;
    void *user;
    int channels;          // the source's (the mixer opens with SDL_GetAudioDeviceFormat's: 2)
    float buf[AUDIO_GRAIN * 8];
    int have;              // floats in buf
    int32_t port;
    volatile int running;
    PlatThread *thread;
};

static void stream_out(void *arg) {
    SDL_AudioStream *s = arg;
    static int16_t grain[AUDIO_GRAIN * 2] __attribute__((aligned(64)));
    const int need = AUDIO_GRAIN * s->channels;
    unsigned errors = 0;
    while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
        for (int tries = 0; s->have < need && tries < 4; tries++) {
            int missing = (need - s->have) * (int)sizeof(float);
            s->pull(s->user, s, missing, missing);
        }
        for (int f = 0; f < AUDIO_GRAIN; f++) {   // the source's channels to stereo, float to 16-bit (silence if short)
            float l = 0, r = 0;
            if ((f + 1) * s->channels <= s->have) {
                const float *x = &s->buf[f * s->channels];
                l = x[0], r = s->channels > 1 ? x[1] : x[0];
            }
            grain[2 * f] = (int16_t)lrintf(fmaxf(-1.f, fminf(1.f, l)) * 32767.f);
            grain[2 * f + 1] = (int16_t)lrintf(fmaxf(-1.f, fminf(1.f, r)) * 32767.f);
        }
        int used = need < s->have ? need : s->have;
        memmove(s->buf, s->buf + used, (size_t)(s->have - used) * sizeof(float));
        s->have -= used;
        if (sceAudioOutOutput(s->port, grain) < 0) {   // blocks for one grain: what paces the thread
            if (errors++ == 0) rt_log("audio: sceAudioOutOutput failed");
            usleep(5000);
        }
    }
    sceAudioOutOutput(s->port, NULL);   // drains the grain still queued
}

bool SDL_InitSubSystem(SDL_InitFlags flags) {
    if (flags & (SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK)) {
        static int done;
        plat_mutex_lock(&pad_lock);
        if (!done) done = 1, pads_open();
        plat_mutex_unlock(&pad_lock);
    }
    return true;
}

bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID dev, SDL_AudioSpec *spec, int *sample_frames) {
    (void)dev;
    if (spec) *spec = (SDL_AudioSpec){SDL_AUDIO_F32, 2, AUDIO_RATE};
    if (sample_frames) *sample_frames = AUDIO_GRAIN;
    return true;
}

SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID dev, const SDL_AudioSpec *spec,
                                           SDL_AudioStreamCallback callback, void *userdata) {
    (void)dev;
    if (!spec || !callback || spec->format != SDL_AUDIO_F32 || spec->channels < 1 || spec->channels > 8 ||
        spec->freq != AUDIO_RATE) {
        rt_log("audio: the console's output takes float 48 kHz from the mixer, not this format");
        return NULL;
    }
    int init = sceAudioOutInit();
    if (init < 0 && init != AUDIO_ALREADY_INITIALISED) return NULL;
    SDL_AudioStream *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->pull = callback, s->user = userdata, s->channels = spec->channels;
    s->port = sceAudioOutOpen(0xff, 0, 0, AUDIO_GRAIN, AUDIO_RATE, 1);   // the system user's main port, 16-bit stereo
    if (s->port < 0) {
        rt_log("audio: sceAudioOutOpen %#x", (unsigned)s->port);
        free(s);
        return NULL;
    }
    return s;
}

bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *s) {
    if (!s || s->thread) return s != NULL;
    __atomic_store_n(&s->running, 1, __ATOMIC_RELEASE);
    s->thread = plat_thread_new(stream_out, s, "audio out");
    return s->thread != NULL;
}

bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *buf, int len) {   // from the callback, on the output thread
    int n = len / (int)sizeof(float), room = (int)(sizeof s->buf / sizeof s->buf[0]) - s->have;
    if (n > room) n = room;
    memcpy(s->buf + s->have, buf, (size_t)n * sizeof(float));
    s->have += n;
    return true;
}

void SDL_DestroyAudioStream(SDL_AudioStream *s) {
    if (!s) return;
    __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
    if (s->thread) plat_thread_join(s->thread);
    sceAudioOutClose(s->port);
    free(s);
}

SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream *s) { return s ? 1 : 0; }
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID dev) { return dev ? "PS5 audio out (main port)" : NULL; }

// ---- the gamepads: id k + 1 is player k
void SDL_UpdateGamepads(void) {
    static struct pad_sample samples[64];
    plat_mutex_lock(&pad_lock);
    if (pad_service && plat_now_ns() >= next_scan_ns) scan(), next_scan_ns = plat_now_ns() + 1000000000u;
    for (int i = 0; i < PAD_PLAYERS; i++) {
        Player *p = &players[i];
        if (p->handle < 0) continue;
        int n = scePadRead(p->handle, samples, 64);
        if (n < 0) p->connected = 0;
        for (int k = 0; k < n && k < 64; k++) {
            p->connected = samples[k].connected != 0;
            if (samples[k].connected && !(samples[k].buttons & PB_INTERCEPTED)) p->last = samples[k];
        }
    }
    plat_mutex_unlock(&pad_lock);
}

SDL_JoystickID *SDL_GetGamepads(int *count) {
    SDL_JoystickID *ids = calloc(PAD_PLAYERS + 1, sizeof *ids);
    int n = 0;
    plat_mutex_lock(&pad_lock);
    for (int i = 0; ids && i < PAD_PLAYERS; i++)
        if (players[i].handle >= 0 && players[i].connected) ids[n++] = (SDL_JoystickID)(i + 1);
    plat_mutex_unlock(&pad_lock);
    if (count) *count = n;
    return ids;
}

SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id) {
    return id >= 1 && id <= PAD_PLAYERS ? &gamepads[id - 1] : NULL;
}
void SDL_CloseGamepad(SDL_Gamepad *g) { (void)g; }

bool SDL_GamepadConnected(SDL_Gamepad *g) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    bool on = players[g->player].handle >= 0 && players[g->player].connected;
    plat_mutex_unlock(&pad_lock);
    return on;
}

SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *g) { return g ? (SDL_JoystickID)(g->player + 1) : 0; }
const char *SDL_GetGamepadName(SDL_Gamepad *g) { return g ? "DualSense" : NULL; }
bool SDL_GamepadHasSensor(SDL_Gamepad *g, SDL_SensorType type) { return (void)g, (void)type, false; }

SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *g) { return g ? 1 : 0; }
bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool default_value) {
    if (props == 1 && name && !strcmp(name, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN)) return true;
    return default_value;
}

static struct pad_sample last_of(SDL_Gamepad *g) {
    plat_mutex_lock(&pad_lock);
    struct pad_sample s = players[g->player].last;
    plat_mutex_unlock(&pad_lock);
    return s;
}

bool SDL_GetGamepadButton(SDL_Gamepad *g, SDL_GamepadButton b) {
    if (!g) return false;
    uint32_t bits = last_of(g).buttons, m = 0;
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: m = PB_CROSS; break;
    case SDL_GAMEPAD_BUTTON_EAST: m = PB_CIRCLE; break;
    case SDL_GAMEPAD_BUTTON_WEST: m = PB_SQUARE; break;
    case SDL_GAMEPAD_BUTTON_NORTH: m = PB_TRIANGLE; break;
    case SDL_GAMEPAD_BUTTON_BACK: m = PB_TOUCH_PAD; break;
    case SDL_GAMEPAD_BUTTON_START: m = PB_OPTIONS; break;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: m = PB_L3; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: m = PB_R3; break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: m = PB_L1; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: m = PB_R1; break;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: m = PB_UP; break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: m = PB_DOWN; break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: m = PB_LEFT; break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: m = PB_RIGHT; break;
    default: break;
    }
    return (bits & m) != 0;
}

// SDL's axes: sticks -32768..32767 with down and right positive (the console's 0..255 already are), triggers 0..32767.
Sint16 SDL_GetGamepadAxis(SDL_Gamepad *g, SDL_GamepadAxis a) {
    if (!g) return 0;
    struct pad_sample s = last_of(g);
    int v;
    switch (a) {
    case SDL_GAMEPAD_AXIS_LEFTX: v = s.left_x; break;
    case SDL_GAMEPAD_AXIS_LEFTY: v = s.left_y; break;
    case SDL_GAMEPAD_AXIS_RIGHTX: v = s.right_x; break;
    case SDL_GAMEPAD_AXIS_RIGHTY: v = s.right_y; break;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return (Sint16)(s.l2 * 32767 / 255);
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return (Sint16)(s.r2 * 32767 / 255);
    default: return 0;
    }
    v = (v - 128) * 256 + (v > 128 ? (v - 128) * 2 : 0);   // 0 -> -32768, 128 -> 0, 255 -> 32766
    return (Sint16)(v > 32767 ? 32767 : v);
}

SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad *g, SDL_GamepadButton b) {
    (void)g;
    return b == SDL_GAMEPAD_BUTTON_SOUTH ? SDL_GAMEPAD_BUTTON_LABEL_CROSS
         : b == SDL_GAMEPAD_BUTTON_EAST ? SDL_GAMEPAD_BUTTON_LABEL_CIRCLE
         : b == SDL_GAMEPAD_BUTTON_WEST ? SDL_GAMEPAD_BUTTON_LABEL_SQUARE
         : b == SDL_GAMEPAD_BUTTON_NORTH ? SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
}

bool SDL_RumbleGamepad(SDL_Gamepad *g, Uint16 low, Uint16 high, Uint32 ms) {   // the console's two motors, 0..255
    (void)ms;   // the game sends each change and the stop; a timed stop is not kept here
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int32_t h = players[g->player].handle;
    plat_mutex_unlock(&pad_lock);
    uint8_t motors[2] = {(uint8_t)(low >> 8), (uint8_t)(high >> 8)};   // large (left), small (right)
    return h >= 0 && scePadSetVibration(h, motors) >= 0;
}

bool SDL_RumbleGamepadTriggers(SDL_Gamepad *g, Uint16 left, Uint16 right, Uint32 ms) {
    return (void)g, (void)left, (void)right, (void)ms, false;
}

// ---- events and the controller's motion sensors: none read yet (PW_MOTION finds no sensor)
void SDL_SetEventEnabled(Uint32 type, bool enabled) { (void)type, (void)enabled; }
bool SDL_SetGamepadSensorEnabled(SDL_Gamepad *g, SDL_SensorType type, bool enabled) {
    return (void)g, (void)type, (void)enabled, false;
}
float SDL_GetGamepadSensorDataRate(SDL_Gamepad *g, SDL_SensorType type) { return (void)g, (void)type, 0.0f; }
bool SDL_GetGamepadSensorData(SDL_Gamepad *g, SDL_SensorType type, float *data, int num_values) {
    (void)g, (void)type;
    for (int i = 0; data && i < num_values; i++) data[i] = 0;
    return false;
}

// ---- (ps5) newer SDL calls (wheels, pad type/vendor/battery, audio driver name, stream pitch, message
// box): the console has one DualSense through scePad and no other joysticks, so these answer as a system without them.
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *g) { return (void)g, SDL_GAMEPAD_TYPE_PS5; }
Uint16 SDL_GetGamepadVendor(SDL_Gamepad *g) { return (void)g, 0x054c; }   // Sony
SDL_PowerState SDL_GetGamepadPowerInfo(SDL_Gamepad *g, int *percent) {   // not read from scePad yet
    (void)g;
    if (percent) *percent = -1;
    return SDL_POWERSTATE_UNKNOWN;
}
int SDL_AddGamepadMapping(const char *mapping) { return (void)mapping, 0; }
bool SDL_SetHint(const char *name, const char *value) { return (void)name, (void)value, true; }
SDL_JoystickID *SDL_GetJoysticks(int *count) {
    if (count) *count = 0;
    return NULL;
}
bool SDL_IsGamepad(SDL_JoystickID id) { return (void)id, false; }
SDL_JoystickType SDL_GetJoystickTypeForID(SDL_JoystickID id) { return (void)id, SDL_JOYSTICK_TYPE_UNKNOWN; }
SDL_Joystick *SDL_OpenJoystick(SDL_JoystickID id) { return (void)id, NULL; }
void SDL_CloseJoystick(SDL_Joystick *j) { (void)j; }
const char *SDL_GetJoystickName(SDL_Joystick *j) { return (void)j, NULL; }
SDL_GUID SDL_GetJoystickGUID(SDL_Joystick *j) {
    (void)j;
    SDL_GUID g;
    memset(&g, 0, sizeof g);
    return g;
}
void SDL_GUIDToString(SDL_GUID guid, char *out, int cap) {
    (void)guid;
    if (out && cap > 0) out[0] = 0;
}
int SDL_GetNumJoystickAxes(SDL_Joystick *j) { return (void)j, 0; }
int SDL_GetNumJoystickHats(SDL_Joystick *j) { return (void)j, 0; }
int SDL_GetNumJoystickButtons(SDL_Joystick *j) { return (void)j, 0; }
const char *SDL_GetCurrentAudioDriver(void) { return "ps5"; }
bool SDL_SetAudioStreamFrequencyRatio(SDL_AudioStream *s, float ratio) { return (void)s, (void)ratio, true; }   // pitch: not yet
bool SDL_ShowSimpleMessageBox(SDL_MessageBoxFlags flags, const char *title, const char *message, SDL_Window *w) {
    (void)flags, (void)w;
    void rt_log(const char *fmt, ...);
    rt_log("message box (no window on the console): %s: %s", title ? title : "", message ? message : "");
    return true;
}
