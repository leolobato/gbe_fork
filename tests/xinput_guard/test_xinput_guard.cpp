// The XInput guard against fake XInput libraries beside this program. See build.sh.
#include "dll/xinput_guard.h"

#include <windows.h>
#include <xinput.h>
#include <cstdio>

struct Library {
    HMODULE module;
    DWORD (WINAPI *get)(DWORD, XINPUT_STATE *);
    DWORD (WINAPI *get_ex)(DWORD, XINPUT_STATE *);
    DWORD (WINAPI *set)(DWORD, XINPUT_VIBRATION *);
    DWORD (WINAPI *keystroke)(DWORD, DWORD, PXINPUT_KEYSTROKE);
    void (*fake_set)(WORD, SHORT);
    void (*fake_key)(WORD, WORD);
    WORD (*fake_rumble)();

    explicit Library(const char *name) : module(LoadLibraryA(name))
    {
        load(get, "XInputGetState");
        load(get_ex, MAKEINTRESOURCEA(100));
        load(set, "XInputSetState");
        load(keystroke, "XInputGetKeystroke");
        load(fake_set, "fake_set");
        load(fake_key, "fake_key");
        load(fake_rumble, "fake_rumble");
    }

    template <typename T> void load(T &out, const char *name) { out = reinterpret_cast<T>(GetProcAddress(module, name)); }

    XINPUT_STATE state()
    {
        XINPUT_STATE out{};
        get(0, &out);
        return out;
    }
};

static int failures = 0;
#define CHECK(x) do { if (!(x)) { ++failures; printf("line %d: %s\n", __LINE__, #x); } } while (0)

// Waits by the clock the guard uses: on a busy machine it can run behind Sleep.
static void wait_ms(ULONGLONG ms)
{
    const ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < ms) Sleep(10);
}

int main()
{
    xinput_guard_install();
    Library pad("xinput1_4.dll");
    CHECK(pad.get && pad.get_ex && pad.keystroke && pad.fake_set);

    // a game that never reads an action keeps its controller
    pad.fake_set(XINPUT_GAMEPAD_A, 1000);
    CHECK(pad.state().Gamepad.wButtons == XINPUT_GAMEPAD_A);
    const DWORD shown = pad.state().dwPacketNumber;

    // reading actions: connected, neutral, one change of packet and then none
    xinput_guard_action_read(0);
    CHECK(pad.state().Gamepad.wButtons == 0 && pad.state().Gamepad.sThumbLX == 0);
    const DWORD packet = pad.state().dwPacketNumber;
    CHECK(packet != shown);
    pad.fake_set(XINPUT_GAMEPAD_B, 2000);
    CHECK(pad.state().Gamepad.wButtons == 0 && pad.state().dwPacketNumber == packet);
    XINPUT_STATE ex{};
    CHECK(pad.get_ex(0, &ex) == ERROR_SUCCESS && ex.Gamepad.wButtons == 0);
    CHECK(pad.get(1, &ex) == ERROR_DEVICE_NOT_CONNECTED);

    // the emulator still reads the controller, and rumble still goes through
    {
        Xinput_Guard_Own_Read own;
        CHECK(pad.state().Gamepad.wButtons == XINPUT_GAMEPAD_B);
    }
    CHECK(pad.state().Gamepad.wButtons == 0);
    XINPUT_VIBRATION rumble{1234, 0};
    CHECK(pad.set(0, &rumble) == ERROR_SUCCESS && pad.fake_rumble() == 1234);

    // keystrokes are held back too
    XINPUT_KEYSTROKE key{};
    pad.fake_key(VK_PAD_A, XINPUT_KEYSTROKE_KEYDOWN);
    pad.fake_key(VK_PAD_A, XINPUT_KEYSTROKE_KEYUP);
    CHECK(pad.keystroke(0, 0, &key) == ERROR_EMPTY);

    // a loading screen that asks for neither doesn't bring it back
    xinput_guard_action_read(0);
    wait_ms(800);
    CHECK(pad.state().Gamepad.wButtons == 0);

    // a game that goes on with XInput alone gets it back, without the button it already held
    wait_ms(700);
    pad.fake_set(XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X, 3000);
    CHECK(pad.state().Gamepad.wButtons == XINPUT_GAMEPAD_X && pad.state().Gamepad.sThumbLX == 3000);
    pad.fake_set(0, 0);
    pad.state();
    pad.fake_set(XINPUT_GAMEPAD_B, 0);
    CHECK(pad.state().Gamepad.wButtons == XINPUT_GAMEPAD_B);

    // a key the game saw go down is released even while the controller is hidden
    pad.fake_key(VK_PAD_X, XINPUT_KEYSTROKE_KEYDOWN);
    CHECK(pad.keystroke(0, 0, &key) == ERROR_SUCCESS && key.VirtualKey == VK_PAD_X);
    xinput_guard_action_read(0);
    pad.fake_key(VK_PAD_X, XINPUT_KEYSTROKE_KEYUP);
    CHECK(pad.keystroke(0, 0, &key) == ERROR_SUCCESS && (key.Flags & XINPUT_KEYSTROKE_KEYUP));

    // a menu that reads only keystrokes gets its first press
    xinput_guard_action_read(0);
    CHECK(pad.keystroke(XUSER_INDEX_ANY, 0, &key) == ERROR_EMPTY);
    wait_ms(700);
    CHECK(pad.keystroke(XUSER_INDEX_ANY, 0, &key) == ERROR_EMPTY);
    pad.fake_key(VK_PAD_B, XINPUT_KEYSTROKE_KEYDOWN);
    CHECK(pad.keystroke(XUSER_INDEX_ANY, 0, &key) == ERROR_SUCCESS && key.VirtualKey == VK_PAD_B);

    // a library the game loads later is hooked already
    Library late("xinput1_3.dll");
    late.fake_set(XINPUT_GAMEPAD_A, 0);
    CHECK(late.state().Gamepad.wButtons == XINPUT_GAMEPAD_A);
    xinput_guard_action_read(0);
    CHECK(late.state().Gamepad.wButtons == 0 && pad.state().Gamepad.wButtons == 0);

    printf("%s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
