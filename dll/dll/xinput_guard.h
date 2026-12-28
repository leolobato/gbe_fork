/* This file is part of the Goldberg Emulator, licensed as the rest of it (LGPL-3.0-or-later). */
#ifndef __INCLUDED_XINPUT_GUARD_H__
#define __INCLUDED_XINPUT_GUARD_H__

// Steam keeps a controller away from a game's own XInput while it gives the game that controller's Steam Input actions,
// or a game that reads both gets every press twice. This does the same inside the game's process, by hooking the XInput
// libraries: while the game reads a controller's actions, its XInput state is connected and neutral.
// Rumble and capabilities are not touched, and a game that stops reading actions gets its XInput controller back.

// Loads and hooks the XInput libraries, once. Call it before the game has started to read its controllers.
void xinput_guard_install();

// The game read an action of this controller (0-3) that has something bound. Does nothing without the hooks.
void xinput_guard_action_read(unsigned int gamepad);

// The emulator reads the controllers itself on this thread until this goes out of scope. One at a time.
struct Xinput_Guard_Own_Read {
    Xinput_Guard_Own_Read();
    ~Xinput_Guard_Own_Read();
};

#endif // __INCLUDED_XINPUT_GUARD_H__
