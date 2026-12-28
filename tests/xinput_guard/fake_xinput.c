/* An XInput library whose controller the test sets, for test_xinput_guard.cpp. */
#include <windows.h>
#include <xinput.h>

static XINPUT_STATE current;
static XINPUT_KEYSTROKE keys[16];
static int key_count, key_next;
static WORD rumble;

__declspec(noinline) DWORD WINAPI XInputGetState(DWORD index, XINPUT_STATE *state)
{
    if (index) return ERROR_DEVICE_NOT_CONNECTED;
    *state = current;
    return ERROR_SUCCESS;
}

__declspec(noinline) DWORD WINAPI fake_get_state_ex(DWORD index, XINPUT_STATE *state)
{
    if (index) return ERROR_DEVICE_NOT_CONNECTED;
    *state = current;
    state->Gamepad.wButtons |= current.Gamepad.wButtons ? 0x0400 : 0;
    return ERROR_SUCCESS;
}

__declspec(noinline) DWORD WINAPI XInputSetState(DWORD index, XINPUT_VIBRATION *vibration)
{
    if (index) return ERROR_DEVICE_NOT_CONNECTED;
    rumble = vibration->wLeftMotorSpeed;
    return ERROR_SUCCESS;
}

__declspec(noinline) DWORD WINAPI XInputGetKeystroke(DWORD index, DWORD reserved, PXINPUT_KEYSTROKE key)
{
    if (key_next == key_count) return ERROR_EMPTY;
    *key = keys[key_next++];
    return ERROR_SUCCESS;
}

void fake_set(WORD buttons, SHORT x)
{
    ++current.dwPacketNumber;
    current.Gamepad.wButtons = buttons;
    current.Gamepad.sThumbLX = x;
}

void fake_key(WORD key, WORD flags)
{
    if (key_next == key_count) key_next = key_count = 0;
    ZeroMemory(&keys[key_count], sizeof(keys[0]));
    keys[key_count].VirtualKey = key;
    keys[key_count++].Flags = flags;
}

WORD fake_rumble(void) { return rumble; }
