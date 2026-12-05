#include "linux_input.h"

#include "esc_key_tracker.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#if USE_DESKTOP
#include <SDL.h>

#include <atomic>
#else
#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>
#endif

#ifndef APP_KEY_INPUT_DEVICE
#define APP_KEY_INPUT_DEVICE ""
#endif

namespace platform {
namespace {

std::array<lv_obj_t*, kNavKeyCount> nav_buttons{};
uint32_t last_key = 0;
bool last_key_pressed = false;

// True while a text-entry dialog (sudo password) owns the keyboard: the nav
// router then only dispatches ESC/Enter and letters flow into the lv_group.
bool g_text_input_mode = false;

// Global shortcut sink (screenshot): sees every key press before nav/text
// routing, so shortcuts fire regardless of who holds the keyboard focus.
GlobalKeyListener global_key_listener = nullptr;
void* global_key_listener_user_data = nullptr;
uint32_t last_global_key = 0;
uint32_t last_global_tick = 0;

// Physical ESC state (hold-to-return-home hint), fed straight from the raw
// key sources so Backspace/grave (also Back) never count as ESC. LVGL thread
// only; see esc_key_tracker.h for the lost-release recovery.
EscKeyTracker g_esc_tracker;

#if USE_DESKTOP
// SDL event watches may run on whichever thread pushes the event, so the watch
// only records ESC here; the LVGL thread applies it from the keyboard indev's
// read cycle (key_event_cb), which already runs every refresh - no extra timer.
// Two lock-free slots: the latest state, plus a release generation bumped on
// every key-up/cancel. The generation keeps release boundaries that the latest
// state alone would merge: up+down between two reads must still end the old
// hold (and restart the 500 ms clock), not look like one continuous hold.
constexpr int kSdlEscSource = -1;
constexpr int kSdlEscNone = -1;
std::atomic<int> g_sdl_esc_pending{kSdlEscNone};
std::atomic<uint32_t> g_sdl_esc_releases{0};
uint32_t g_sdl_esc_releases_seen = 0; // LVGL thread only

// Watch side (any thread). A release bumps the generation before publishing
// the state, so a drain that sees the new state also sees the release.
void post_sdl_esc(bool down) {
    if (!down) {
        g_sdl_esc_releases.fetch_add(1, std::memory_order_acq_rel);
    }
    g_sdl_esc_pending.store(down ? 1 : 0, std::memory_order_release);
}

// LVGL thread.
void drain_sdl_esc() {
    const int pending = g_sdl_esc_pending.exchange(kSdlEscNone, std::memory_order_acq_rel);
    const uint32_t releases = g_sdl_esc_releases.load(std::memory_order_acquire);
    if (releases != g_sdl_esc_releases_seen) {
        g_sdl_esc_releases_seen = releases;
        g_esc_tracker.set(kSdlEscSource, false); // end the hold that was released
    }
    if (pending != kSdlEscNone) {
        g_esc_tracker.set(kSdlEscSource, pending != 0);
    }
}
#endif

// Debounce for the Cardputer's matrix keyboard: one physical tap can bounce
// into several press/release pairs, each firing a nav action. Ignore repeats of
// the same action inside this window. Default 250 ms (was 160, which still
// double-fired on some units); override with ~/.bruce/keys.conf holding a
// single number of milliseconds (50-1000), or BRUCE_KEY_DEBOUNCE_MS.
uint32_t key_debounce_ms() {
    static const uint32_t value = [] {
        long ms = 250;
        if (const char* env = std::getenv("BRUCE_KEY_DEBOUNCE_MS"); env && env[0] != '\0') {
            ms = std::strtol(env, nullptr, 10);
        } else if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
            if (FILE* f = std::fopen((std::string(home) + "/.bruce/keys.conf").c_str(), "r")) {
                long v = 0;
                if (std::fscanf(f, "%ld", &v) == 1) ms = v;
                std::fclose(f);
            }
        }
        return static_cast<uint32_t>(std::clamp<long>(ms, 50, 1000));
    }();
    return value;
}
uint32_t last_dispatch_tick = 0;
size_t last_dispatch_index = kNavKeyCount;

// Cardputer keyboard mapping (same everywhere in the app):
//   ESC              -> slot 0  (back; quits at the root menu)
//   F / up, Z / left -> slot 1  (previous item)
//   Enter / Ok       -> slot 2  (select / run)
//   X / down, C /right-> slot 3  (next item)
//   T                -> slot 4  (theme toggle)
//   4 5 6 7 8        -> slots 0-4, left to right: the number keys sit right
//                       under the nav-bar labels (same as other CardputerZero
//                       apps). Slot 0 is Back; the root menu leaves it unbound,
//                       so 4 can never quit the app.
// Left/right and up/down both just step the 1-D menu selection, so the carousel
// (horizontal) and the tool lists (vertical) each feel natural. Back is ESC
// or 4 in sub-screens; the root menu has no Back, so no keystroke quits the app.
size_t nav_key_to_index(uint32_t key) {
    switch (key) {
        case LV_KEY_ESC:
        case '4':
            return 0;
        case 'f':
        case 'F':
        case 'z':
        case 'Z':
        case LV_KEY_UP:
        case LV_KEY_LEFT:
        case LV_KEY_PREV:
        case '5':
            return 1;
        case LV_KEY_ENTER:
        case '6':
            return 2;
        case 'x':
        case 'X':
        case 'c':
        case 'C':
        case LV_KEY_DOWN:
        case LV_KEY_RIGHT:
        case LV_KEY_NEXT:
        case '7':
            return 3;
        case 't':
        case 'T':
        case '8':
            return 4;
        default:
            return kNavKeyCount;
    }
}

void dispatch_nav_key(uint32_t key) {
    // Text-entry mode: digits are text (a password, a terminal command), never
    // nav - '6' must not submit the dialog it is being typed into.
    if (g_text_input_mode && key >= '0' && key <= '9') {
        return;
    }
    const auto index = nav_key_to_index(key);
    if (index >= nav_buttons.size()) {
        return;
    }

    // Text-entry mode (sudo password dialog): letters, arrows and theme keys
    // must reach the focused textarea via the indev's lv_group instead. Only
    // ESC (cancel, slot 0) and Enter (submit, slot 2) keep their nav meaning -
    // the dialog re-pointed those slots to its own callbacks.
    if (g_text_input_mode && index != 0 && index != 2) {
        return;
    }

    // Swallow bounces / key-repeat of the same action within the debounce window.
    const uint32_t now = lv_tick_get();
    if (index == last_dispatch_index && (now - last_dispatch_tick) < key_debounce_ms()) {
        return;
    }
    last_dispatch_index = index;
    last_dispatch_tick = now;

    auto* button = nav_buttons[index];
    if (!button || !lv_obj_is_valid(button) || !lv_obj_has_flag(button, LV_OBJ_FLAG_CLICKABLE)) {
        return;
    }

    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
}

bool emit_global_key(uint32_t key) {
    return global_key_listener &&
           global_key_listener(key, global_key_listener_user_data);
}

// Single key state machine for both input paths (LVGL indev events on device,
// SDL event watch on desktop). Shortcuts get first refusal; unconsumed keys
// keep flowing to the nav router.
void route_key_state(uint32_t key, bool pressed) {
    if (pressed && (!last_key_pressed || last_key != key)) {
        // Same bounce window as the nav router: one physical tap must not
        // capture several screenshots.
        const uint32_t now = lv_tick_get();
        if (key != last_global_key || (now - last_global_tick) >= key_debounce_ms()) {
            last_global_key = key;
            last_global_tick = now;
            if (emit_global_key(key)) {
                last_key = key;
                last_key_pressed = true;
                return;
            }
        }
        dispatch_nav_key(key);
    }

    last_key = key;
    last_key_pressed = pressed;
}

void key_event_cb(lv_event_t* event) {
    LV_UNUSED(event);

#if USE_DESKTOP
    drain_sdl_esc();
#endif

    auto* indev = lv_indev_active();
    if (!indev) {
        return;
    }

    const auto key = lv_indev_get_key(indev);
    const bool pressed = lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED;

    route_key_state(key, pressed);
}

#if !USE_DESKTOP
struct EvdevKeypad {
    int fd{-1};
    lv_indev_state_t state{LV_INDEV_STATE_RELEASED};
    uint32_t key{0};
    bool shift{false}; // left/right shift held while typing (text mode)
    bool sym{false};   // sym layer active (held, or latched by the keyboard firmware)
};

// Live keypads, for the ESC hardware check during a hold (reconcile_esc_key).
std::vector<EvdevKeypad*> g_keypads;

// Current hardware state of KEY_ESC on `fd`: 1 down, 0 up, -1 query failed.
int read_hardware_esc(int fd) {
    unsigned long key_bits[(KEY_MAX / (sizeof(unsigned long) * 8)) + 1] = {};
    if (ioctl(fd, EVIOCGKEY(sizeof(key_bits)), key_bits) < 0) {
        return -1;
    }
    const auto bits_per_word = sizeof(unsigned long) * 8;
    return (key_bits[KEY_ESC / bits_per_word] >> (KEY_ESC % bits_per_word)) & 1UL ? 1 : 0;
}

uint32_t map_evdev_key(uint16_t code) {
    switch (code) {
        // Back: the Cardputer's top-left key reports ESC or GRAVE depending on
        // the keymap; Backspace is an intuitive fallback. All route to "back".
        case KEY_ESC:
        case KEY_GRAVE:
            return LV_KEY_ESC;
        case KEY_BACKSPACE:
            // "Back" in nav mode; delete-a-character while typing (text mode).
            return g_text_input_mode ? LV_KEY_BACKSPACE : LV_KEY_ESC;
        case KEY_F:
            return 'f';
        case KEY_Z:
            return 'z';
        case KEY_X:
            return 'x';
        case KEY_C:
            return 'c';
        case KEY_T:
            return 't';
        case KEY_ENTER:
        case KEY_KPENTER:
            return LV_KEY_ENTER;
        case KEY_SPACE:
            return ' ';
        case KEY_MINUS:
            return '-';
        case KEY_EQUAL:
            return '=';
        case KEY_COMMA:
            return ',';
        case KEY_DOT:
            return '.';
        case KEY_SLASH:
            return '/';
        case KEY_SEMICOLON:
            return ';';
        case KEY_APOSTROPHE:
            return '\'';
        case KEY_SYSRQ:
            return kKeyPrintScreen;
        default:
            break;
    }
    // Full keyboard for text entry (sudo password): letters and the number row.
    // KEY_1..KEY_9 are contiguous, KEY_0 trails them.
    // evdev letter codes follow the QWERTY rows, not the alphabet.
    if (code >= KEY_Q && code <= KEY_P) {
        return static_cast<uint32_t>("qwertyuiop"[code - KEY_Q]);
    }
    if (code >= KEY_A && code <= KEY_L) {
        return static_cast<uint32_t>("asdfghjkl"[code - KEY_A]);
    }
    if (code >= KEY_Z && code <= KEY_M) {
        return static_cast<uint32_t>("zxcvbnm"[code - KEY_Z]);
    }
    if (code >= KEY_1 && code <= KEY_9) {
        return static_cast<uint32_t>('1' + (code - KEY_1));
    }
    if (code == KEY_0) {
        return '0';
    }
    return 0;
}

// The sym key (KEY_CD) switches the matrix to a layer that reports unrelated
// evdev codes (e.g. sym+1 -> KEY_LEFTBRACE). Decode them to the blue key legends.
uint32_t map_sym_key(uint16_t code) {
    switch (code) {
        case KEY_LEFTBRACE: return '!';           // 1
        case KEY_RIGHTBRACE: return '@';          // 2
        case KEY_SEMICOLON: return '#';           // 3
        case KEY_APOSTROPHE: return '$';          // 4
        case KEY_GRAVE: return '%';               // 5
        case KEY_BACKSLASH: return '^';           // 6
        case KEY_COMMA: return '&';               // 7
        case KEY_DOT: return '*';                 // 8
        case KEY_SLASH: return '(';               // 9
        case KEY_MUHENKAN: return ')';            // 0
        case KEY_KPASTERISK: return '~';          // Q
        case KEY_NUMLOCK: return '`';             // W
        case KEY_SCROLLLOCK: return '_';          // E
        case KEY_KP7: return '-';                 // R
        case KEY_KP8: return '+';                 // T
        case KEY_KP9: return '=';                 // Y
        case KEY_KPMINUS: return '[';             // U
        case KEY_KP4: return ']';                 // I
        case KEY_KP5: return '{';                 // O
        case KEY_KP6: return '}';                 // P
        case KEY_KP1: return ';';                 // A
        case KEY_KP2: return ':';                 // S
        case KEY_KP3: return '\'';                // D
        case KEY_KP0: return '"';                 // G
        case KEY_KPDOT: return '<';               // H
        case KEY_ZENKAKUHANKAKU: return '>';      // J
        case KEY_102ND: return '\\';               // K
        case KEY_RO: return '|';                  // L
        case KEY_KATAKANA: return ',';            // V
        case KEY_HIRAGANA: return '.';            // B
        case KEY_HENKAN: return '/';              // N
        case KEY_KATAKANAHIRAGANA: return '?';    // M
        default: return 0;
    }
}

// Shift variant of a mapped character: uppercase letters, the shifted number
// row and common punctuation. Non-characters (ESC/Enter/LV_KEY_*) pass through.
uint32_t shifted_key(uint32_t key, bool shift) {
    if (!shift) {
        return key;
    }
    if (key >= 'a' && key <= 'z') {
        return key - 'a' + 'A';
    }
    switch (key) {
        case '1': return '!';
        case '2': return '@';
        case '3': return '#';
        case '4': return '$';
        case '5': return '%';
        case '6': return '^';
        case '7': return '&';
        case '8': return '*';
        case '9': return '(';
        case '0': return ')';
        case '-': return '_';
        case '=': return '+';
        case ',': return '<';
        case '.': return '>';
        case '/': return '?';
        case ';': return ':';
        case '\'': return '"';
        default: return key;
    }
}

bool has_nav_keys(int fd) {
    unsigned long key_bits[(KEY_MAX / (sizeof(unsigned long) * 8)) + 1] = {};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
        return false;
    }

    auto has_key = [&](int code) {
        const auto bits_per_word = static_cast<int>(sizeof(unsigned long) * 8);
        return (key_bits[code / bits_per_word] & (1UL << (code % bits_per_word))) != 0;
    };

    return has_key(KEY_F) || has_key(KEY_Z) || has_key(KEY_X) || has_key(KEY_C) ||
           has_key(KEY_T) || has_key(KEY_ENTER) || has_key(KEY_SYSRQ);
}

void evdev_read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    auto* keypad = static_cast<EvdevKeypad*>(lv_indev_get_driver_data(indev));
    if (!keypad) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    input_event input{};
    ssize_t n = 0;
    while ((n = read(keypad->fd, &input, sizeof(input))) == sizeof(input)) {
        if (input.type == EV_SYN) {
            // Kernel queue overflowed: ESC events may be lost. Re-read the
            // real key state at the next SYN_REPORT (evdev resync protocol).
            if (input.code == SYN_DROPPED) {
                g_esc_tracker.syn_dropped(keypad->fd);
            } else if (input.code == SYN_REPORT && g_esc_tracker.resync_pending(keypad->fd)) {
                g_esc_tracker.resynced(keypad->fd, read_hardware_esc(keypad->fd));
            }
            continue;
        }
        if (input.type != EV_KEY) {
            continue;
        }
        // Raw physical ESC, any layer (the launcher's 3 s watchdog also reads
        // plain KEY_ESC). value 2 = autorepeat, not a state change.
        if (input.code == KEY_ESC) {
            g_esc_tracker.key(keypad->fd, input.value);
        }
        if (input.code == KEY_LEFTSHIFT || input.code == KEY_RIGHTSHIFT) {
            keypad->shift = input.value != 0;
            continue;
        }

        if (input.code == KEY_CD) {
            keypad->sym = input.value != 0;
            continue;
        }

        const auto key = keypad->sym ? map_sym_key(input.code) : map_evdev_key(input.code);
        if (!key || input.value == 2) {
            continue;
        }

        keypad->key = keypad->sym ? key : shifted_key(key, keypad->shift);
        keypad->state = input.value ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        data->continue_reading = true;
        break;
    }
    // Device gone or broken (ENODEV etc.): its ESC can't be held any more.
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        g_esc_tracker.remove(keypad->fd);
    }

    data->key = keypad->key;
    data->state = keypad->state;
}

void evdev_delete_cb(lv_event_t* event) {
    auto* indev = static_cast<lv_indev_t*>(lv_event_get_target(event));
    auto* keypad = static_cast<EvdevKeypad*>(lv_indev_get_driver_data(indev));
    if (!keypad) {
        return;
    }

    g_esc_tracker.remove(keypad->fd);
    g_keypads.erase(std::remove(g_keypads.begin(), g_keypads.end(), keypad), g_keypads.end());
    if (keypad->fd >= 0) {
        close(keypad->fd);
    }
    delete keypad;
}

lv_indev_t* create_keypad_from_fd(int fd) {
    auto* keypad = new EvdevKeypad;
    keypad->fd = fd;

    auto* indev = lv_indev_create();
    if (!indev) {
        delete keypad;
        close(fd);
        return nullptr;
    }

    lv_indev_set_type(indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(indev, evdev_read_cb);
    lv_indev_set_driver_data(indev, keypad);
    lv_indev_add_event_cb(indev, evdev_delete_cb, LV_EVENT_DELETE, nullptr);
    g_keypads.push_back(keypad);
    attach_key_router(indev);
    return indev;
}

lv_indev_t* try_create_keypad(const char* path) {
    if (!path || path[0] == '\0') {
        return nullptr;
    }

    const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        LV_LOG_WARN("failed to open input device %s: %s", path, strerror(errno));
        return nullptr;
    }

    if (!has_nav_keys(fd)) {
        close(fd);
        return nullptr;
    }

    LV_LOG_INFO("using evdev key input %s", path);
    return create_keypad_from_fd(fd);
}

void discover_keypads(lv_display_t* display) {
    const char* configured_device = APP_KEY_INPUT_DEVICE;
    if (configured_device[0] != '\0') {
        auto* indev = try_create_keypad(configured_device);
        if (indev) {
            lv_indev_set_display(indev, display);
        }
        return;
    }

    auto* dir = opendir("/dev/input");
    if (!dir) {
        LV_LOG_WARN("failed to open /dev/input: %s", strerror(errno));
        return;
    }

    while (auto* entry = readdir(dir)) {
        if (std::strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }

        std::string path = "/dev/input/";
        path += entry->d_name;
        auto* indev = try_create_keypad(path.c_str());
        if (indev) {
            lv_indev_set_display(indev, display);
        }
    }

    closedir(dir);
}
#endif

#if USE_DESKTOP
// LVGL's stock SDL keyboard maps only control/text keys, so PrintScreen never
// reaches the key router through it. Watch SDL events directly; for OS input
// the watch runs on the main thread during lv_timer_handler's SDL poll, before
// LVGL sees the event, and the key never re-enters the indev pipeline (no
// double dispatch). An event pushed from another thread runs the watch on that
// thread, so ESC only records state (post_sdl_esc) and never touches LVGL.
int sdl_key_watch(void* user_data, SDL_Event* event) {
    LV_UNUSED(user_data);
    if (!event) {
        return 0;
    }
    // Losing the window or going to the background ends any ESC hold, in case
    // SDL does not synthesize the key-up.
    if ((event->type == SDL_WINDOWEVENT && event->window.event == SDL_WINDOWEVENT_FOCUS_LOST) ||
        event->type == SDL_APP_WILLENTERBACKGROUND) {
        post_sdl_esc(false);
        return 0;
    }
    if (event->type != SDL_KEYDOWN && event->type != SDL_KEYUP) {
        return 0;
    }
    // Physical ESC for the hold hint, tracked from the raw SDL down/up pair;
    // LVGL's SDL keyboard still delivers it as Back.
    if (event->key.keysym.sym == SDLK_ESCAPE) {
        if (!event->key.repeat) {
            post_sdl_esc(event->type == SDL_KEYDOWN);
        }
        return 0;
    }
    if (event->key.keysym.sym != SDLK_PRINTSCREEN) {
        return 0;
    }
    route_key_state(kKeyPrintScreen, event->type == SDL_KEYDOWN);
    return 0;
}
#endif

} // namespace

void init_key_input(lv_display_t* display) {
#if !USE_DESKTOP
    discover_keypads(display);
#else
    LV_UNUSED(display);
    SDL_AddEventWatch(sdl_key_watch, nullptr);
#endif
}

void attach_key_router(lv_indev_t* indev) {
    if (!indev || lv_indev_get_type(indev) != LV_INDEV_TYPE_KEYPAD) {
        return;
    }

    lv_indev_add_event_cb(indev, key_event_cb, LV_EVENT_KEY, nullptr);
}

void register_nav_button(size_t index, lv_obj_t* button) {
    if (index >= nav_buttons.size()) {
        return;
    }

    nav_buttons[index] = button;
}

void unregister_nav_button(size_t index, lv_obj_t* button) {
    if (index >= nav_buttons.size()) {
        return;
    }

    if (!button || nav_buttons[index] == button) {
        nav_buttons[index] = nullptr;
    }
}

void set_text_input_mode(bool enabled) {
    g_text_input_mode = enabled;
}

bool text_input_mode() {
    return g_text_input_mode;
}

void set_global_key_listener(GlobalKeyListener listener, void* user_data) {
    global_key_listener = listener;
    global_key_listener_user_data = user_data;
}

void clear_global_key_listener(GlobalKeyListener listener, void* user_data) {
    if (global_key_listener == listener && global_key_listener_user_data == user_data) {
        global_key_listener = nullptr;
        global_key_listener_user_data = nullptr;
    }
}

void set_esc_key_listener(EscKeyListener listener, void* user_data) {
    g_esc_tracker.set_listener(listener, user_data);
}

void clear_esc_key_listener(EscKeyListener listener, void* user_data) {
    g_esc_tracker.clear_listener(listener, user_data);
}

void reconcile_esc_key() {
#if USE_DESKTOP
    drain_sdl_esc();
#else
    // Hardware truth per keypad: a release lost without a SYN_DROPPED (or a
    // device that stopped answering) can't keep the hold alive.
    for (auto* keypad : g_keypads) {
        if (keypad && !g_esc_tracker.resync_pending(keypad->fd)) {
            const int hardware = read_hardware_esc(keypad->fd);
            if (hardware < 0) {
                g_esc_tracker.remove(keypad->fd);
            } else {
                g_esc_tracker.set(keypad->fd, hardware != 0);
            }
        }
    }
#endif
}

} // namespace platform
