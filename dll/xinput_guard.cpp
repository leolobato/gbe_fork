/* This file is part of the Goldberg Emulator, licensed as the rest of it (LGPL-3.0-or-later). */

#include "dll/xinput_guard.h"

#if defined(_WIN32) && defined(CONTROLLER_SUPPORT)

#if !defined(WIN32_LEAN_AND_MEAN)
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <xinput.h>

#include "detours/detours.h"

#include <atomic>

// A game that keeps asking XInput this long without reading an action gets its controller back. The time runs from its
// first question after the last action, so a loading screen that asks for neither doesn't count.
#define GUARD_MS 500

typedef DWORD (WINAPI *Get_State)(DWORD, XINPUT_STATE *);
typedef DWORD (WINAPI *Get_Keystroke)(DWORD, DWORD, PXINPUT_KEYSTROKE);

struct Guarded_Pad {
    bool reading; // the game reads this controller's actions
    ULONGLONG asked; // when it first asked XInput after its last action, 0 if it hasn't
    bool hidden; // the last state the game got was the neutral one
    DWORD packet; // the packet number of the last state that wasn't
    WORD down; // buttons down when the game last asked while it was hidden
    WORD held; // those still down when it came back: up for the game until they are released
    ULONGLONG keys; // keystrokes (VK_PAD_*, by their low byte) the game knows are down
};

static SRWLOCK guard_lock = SRWLOCK_INIT;
static Guarded_Pad guarded_pads[XUSER_MAX_COUNT];
static std::atomic<DWORD> own_thread{0};

Xinput_Guard_Own_Read::Xinput_Guard_Own_Read() { own_thread = GetCurrentThreadId(); }
Xinput_Guard_Own_Read::~Xinput_Guard_Own_Read() { own_thread = 0; }

// guard_lock must be held
static bool hides(Guarded_Pad &pad)
{
    if (!pad.reading) return false;
    const ULONGLONG now = GetTickCount64();
    if (!pad.asked) pad.asked = now;
    if (now - pad.asked < GUARD_MS) return true;
    pad.reading = false;
    return false;
}

static void guard_state(DWORD index, XINPUT_STATE *state)
{
    AcquireSRWLockExclusive(&guard_lock);
    Guarded_Pad &pad = guarded_pads[index];
    if (hides(pad)) {
        pad.hidden = true;
        pad.down = state->Gamepad.wButtons;
        ZeroMemory(&state->Gamepad, sizeof(state->Gamepad));
        // one change for the game to see the release, then none
        state->dwPacketNumber = pad.packet ^ 0x80000000;
    } else {
        // the press that ended the actions must not start something in the game's own menu
        if (pad.hidden) pad.held = pad.down;
        pad.hidden = false;
        pad.held &= state->Gamepad.wButtons;
        state->Gamepad.wButtons &= ~pad.held;
        pad.packet = state->dwPacketNumber;
    }
    ReleaseSRWLockExclusive(&guard_lock);
}

// The game asked for keystrokes and there were none: that is a question too, so a menu that reads only keystrokes gets
// its controller back before the first press.
static void guard_no_keystroke(DWORD index)
{
    AcquireSRWLockExclusive(&guard_lock);
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        if (index == i || index == XUSER_INDEX_ANY) hides(guarded_pads[i]);
    }
    ReleaseSRWLockExclusive(&guard_lock);
}

// Whether the game gets this keystroke: any while its controller is shown, and later the release of a key it has seen.
static bool guard_keystroke(const XINPUT_KEYSTROKE &key)
{
    if (key.UserIndex >= XUSER_MAX_COUNT) return true;
    const ULONGLONG bit = 1ull << (key.VirtualKey & 0x3f);
    AcquireSRWLockExclusive(&guard_lock);
    Guarded_Pad &pad = guarded_pads[key.UserIndex];
    const bool hidden = hides(pad);
    bool pass = !hidden;
    if (key.Flags & XINPUT_KEYSTROKE_KEYUP) {
        if (pad.keys & bit) pass = true;
        pad.keys &= ~bit;
    } else if (!hidden) {
        pad.keys |= bit;
    }
    ReleaseSRWLockExclusive(&guard_lock);
    return pass;
}

static const char *const library_names[] = {
    "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll", "xinput1_2.dll", "xinput1_1.dll", "xinputuap.dll",
};
constexpr int LIBRARIES = sizeof(library_names) / sizeof(library_names[0]);
constexpr int LIBRARIES_WITH_EX = 2; // 1_4 and 1_3 have XInputGetStateEx

// The functions before the hooks, by library. They are different code in each, so each library has hooks of its own.
static Get_State real_get_state[LIBRARIES];
static Get_State real_get_state_ex[LIBRARIES]; // ordinal 100, with the Guide button
static Get_Keystroke real_get_keystroke[LIBRARIES];

static DWORD guarded_get_state(Get_State real, DWORD index, XINPUT_STATE *state)
{
    const DWORD ret = real(index, state);
    if (ret == ERROR_SUCCESS && index < XUSER_MAX_COUNT && state && own_thread != GetCurrentThreadId()) guard_state(index, state);
    return ret;
}

template <int N> static DWORD WINAPI hook_get_state(DWORD index, XINPUT_STATE *state)
{
    return guarded_get_state(real_get_state[N], index, state);
}

template <int N> static DWORD WINAPI hook_get_state_ex(DWORD index, XINPUT_STATE *state)
{
    return guarded_get_state(real_get_state_ex[N], index, state);
}

template <int N> static DWORD WINAPI hook_get_keystroke(DWORD index, DWORD reserved, PXINPUT_KEYSTROKE key)
{
    for (int i = 0; i < 64; ++i) {
        const DWORD ret = real_get_keystroke[N](index, reserved, key);
        if (ret == ERROR_EMPTY) guard_no_keystroke(index);
        if (ret != ERROR_SUCCESS || !key || guard_keystroke(*key)) return ret;
    }
    return ERROR_EMPTY;
}

static const struct { Get_State get_state, get_state_ex; Get_Keystroke get_keystroke; } hooks[LIBRARIES] = {
    { hook_get_state<0>, hook_get_state_ex<0>, hook_get_keystroke<0> },
    { hook_get_state<1>, hook_get_state_ex<1>, hook_get_keystroke<1> },
    { hook_get_state<2>, hook_get_state_ex<2>, hook_get_keystroke<2> },
    { hook_get_state<3>, hook_get_state_ex<3>, hook_get_keystroke<3> },
    { hook_get_state<4>, hook_get_state_ex<4>, hook_get_keystroke<4> },
    { hook_get_state<5>, hook_get_state_ex<5>, hook_get_keystroke<5> },
};

static bool attach(void **real, void *function, void *hook)
{
    // one library can forward to another, and one function can have two names: hook it once
    static void *hooked[LIBRARIES * 3];
    static int count = 0;
    if (!function) return false;
    void *const code = DetourCodeFromPointer(function, nullptr);
    for (int i = 0; i < count; ++i) {
        if (hooked[i] == code) return false;
    }

    *real = function;
    if (DetourTransactionBegin() != NO_ERROR) return false;
    if (DetourUpdateThread(GetCurrentThread()) != NO_ERROR || DetourAttach(real, hook) != NO_ERROR) {
        DetourTransactionAbort();
        return false;
    }
    if (DetourTransactionCommit() != NO_ERROR) return false;
    hooked[count++] = code;
    return true;
}

void xinput_guard_install()
{
    static bool installed = false;
    if (installed) return;
    installed = true;

    // the hooks are in this library, so it has to stay
    HMODULE self = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCSTR>(&xinput_guard_install), &self)) return;

    for (int i = 0; i < LIBRARIES; ++i) {
        // Loaded here, and never freed, even when the game hasn't asked for it yet: hooking a library later could change
        // a function another thread is in.
        const HMODULE library = LoadLibraryA(library_names[i]);
        if (!library) continue;

        attach(reinterpret_cast<void **>(&real_get_state[i]), reinterpret_cast<void *>(GetProcAddress(library, "XInputGetState")),
            reinterpret_cast<void *>(hooks[i].get_state));
        if (i < LIBRARIES_WITH_EX) {
            attach(reinterpret_cast<void **>(&real_get_state_ex[i]), reinterpret_cast<void *>(GetProcAddress(library, MAKEINTRESOURCEA(100))),
                reinterpret_cast<void *>(hooks[i].get_state_ex));
        }
        attach(reinterpret_cast<void **>(&real_get_keystroke[i]), reinterpret_cast<void *>(GetProcAddress(library, "XInputGetKeystroke")),
            reinterpret_cast<void *>(hooks[i].get_keystroke));
    }
}

void xinput_guard_action_read(unsigned int gamepad)
{
    if (gamepad >= XUSER_MAX_COUNT) return;
    AcquireSRWLockExclusive(&guard_lock);
    guarded_pads[gamepad].reading = true;
    guarded_pads[gamepad].asked = 0;
    ReleaseSRWLockExclusive(&guard_lock);
}

#else

void xinput_guard_install() {}
void xinput_guard_action_read(unsigned int gamepad) {}
Xinput_Guard_Own_Read::Xinput_Guard_Own_Read() {}
Xinput_Guard_Own_Read::~Xinput_Guard_Own_Read() {}

#endif