/* Copyright (C) 2019 Mr Goldberg
   This file is part of the Goldberg Emulator

   The Goldberg Emulator is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 3 of the License, or (at your option) any later version.

   The Goldberg Emulator is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the Goldberg Emulator; if not, see
   <http://www.gnu.org/licenses/>.  */

#include "dll/steam_controller.h"
#include "dll/xinput_guard.h"

#define JOY_ID_START 10
#define STICK_DPAD 3
#define DEADZONE_BUTTON_STICK 0.3
// A mouse action's speed with the stick all the way at 100%, in pixels per second
#define MOUSE_STICK_SPEED 800.0f
// Movement older than this is dropped when the game doesn't read a mouse action
#define MOUSE_MAX_SECONDS 0.1f



#if !defined(CONTROLLER_SUPPORT)

inline void GamepadInit(void) {}
inline void GamepadShutdown(void) {}
inline void GamepadUpdate(void) {}
inline GAMEPAD_BOOL GamepadIsConnected(GAMEPAD_DEVICE device) { return GAMEPAD_FALSE; }
inline GAMEPAD_BOOL GamepadButtonDown(GAMEPAD_DEVICE device, GAMEPAD_BUTTON button) { return GAMEPAD_FALSE; }
inline float GamepadTriggerLength(GAMEPAD_DEVICE device, GAMEPAD_TRIGGER trigger) { return 0.0; }
inline GAMEPAD_STICKDIR GamepadStickDir(GAMEPAD_DEVICE device, GAMEPAD_STICK stick) { return STICKDIR_CENTER; }
inline void GamepadStickNormXY(GAMEPAD_DEVICE device, GAMEPAD_STICK stick, float* outX, float* outY) {}
inline float GamepadStickLength(GAMEPAD_DEVICE device, GAMEPAD_STICK stick) { return 0.0; }
inline void GamepadSetRumble(GAMEPAD_DEVICE device, float left, float right,  unsigned int rumble_length_ms) {}

#endif



Controller_Action::Controller_Action(ControllerHandle_t controller_handle) {
    this->controller_handle = controller_handle;
}

bool Controller_Map::has_bindings() const
{
    for (const auto &digital : active_digital) {
        if (!digital.second.empty()) return true;
    }
    for (const auto &analog : active_analog) {
        if (!analog.second.first.empty()) return true;
    }
    return false;
}

void Controller_Action::activate_action_set(ControllerDigitalActionHandle_t active_set, std::map<ControllerActionSetHandle_t, struct Controller_Map> &controller_maps) {
    auto map = controller_maps.find(active_set);
    if (map == controller_maps.end()) return;
    // games may activate the same set every frame: that must not drop movement they haven't read yet
    if (this->active_set != active_set) this->mouse_movement.clear();
    this->active_set = active_set;
    this->active_map = map->second;
}

const std::set<int> *Controller_Action::button_id(ControllerDigitalActionHandle_t handle) const {
    auto a = active_map.active_digital.find(handle);
    if (a == active_map.active_digital.end()) return nullptr;
    return &a->second;
}

const std::pair<std::set<int>, enum EInputSourceMode> *Controller_Action::analog_id(ControllerAnalogActionHandle_t handle) const {
    auto a = active_map.active_analog.find(handle);
    if (a == active_map.active_analog.end()) return nullptr;
    return &a->second;
}

// "606" or "606,-303": percent of the default speed for both axes, or for x and y.
static void parse_mouse_percent(const std::string &text, Controller_Mouse *mouse)
{
    const char *at = text.c_str();
    char *end = nullptr;
    const float x = std::strtof(at, &end);
    if (end == at || !std::isfinite(x)) return;
    mouse->percent_x = mouse->percent_y = x;
    if (*end != ',') return;
    at = end + 1;
    const float y = std::strtof(at, &end);
    if (end != at && std::isfinite(y)) mouse->percent_y = y;
}



const std::map<std::string, int> Steam_Controller::button_strings = {
    {"DUP", BUTTON_DPAD_UP},
    {"DDOWN", BUTTON_DPAD_DOWN},
    {"DLEFT", BUTTON_DPAD_LEFT},
    {"DRIGHT", BUTTON_DPAD_RIGHT},
    {"START", BUTTON_START},
    {"BACK", BUTTON_BACK},
    {"LSTICK", BUTTON_LEFT_THUMB},
    {"RSTICK", BUTTON_RIGHT_THUMB},
    {"LBUMPER", BUTTON_LEFT_SHOULDER},
    {"RBUMPER", BUTTON_RIGHT_SHOULDER},
    {"A", BUTTON_A},
    {"B", BUTTON_B},
    {"X", BUTTON_X},
    {"Y", BUTTON_Y},
    {"DLTRIGGER", BUTTON_LTRIGGER},
    {"DRTRIGGER", BUTTON_RTRIGGER},
    {"DLJOYUP", BUTTON_STICK_LEFT_UP},
    {"DLJOYDOWN", BUTTON_STICK_LEFT_DOWN},
    {"DLJOYLEFT", BUTTON_STICK_LEFT_LEFT},
    {"DLJOYRIGHT", BUTTON_STICK_LEFT_RIGHT},
    {"DRJOYUP", BUTTON_STICK_RIGHT_UP},
    {"DRJOYDOWN", BUTTON_STICK_RIGHT_DOWN},
    {"DRJOYLEFT", BUTTON_STICK_RIGHT_LEFT},
    {"DRJOYRIGHT", BUTTON_STICK_RIGHT_RIGHT},
};

const std::map<std::string, int> Steam_Controller::analog_strings = {
    {"LTRIGGER", TRIGGER_LEFT},
    {"RTRIGGER", TRIGGER_RIGHT},
    {"LJOY", STICK_LEFT + JOY_ID_START},
    {"RJOY", STICK_RIGHT + JOY_ID_START},
    {"DPAD", STICK_DPAD + JOY_ID_START},
};

const std::map<std::string, enum EInputSourceMode> Steam_Controller::analog_input_modes = {
    {"joystick_move", k_EInputSourceMode_JoystickMove},
    {"joystick_camera", k_EInputSourceMode_JoystickCamera},
    {"trigger", k_EInputSourceMode_Trigger},
    {"absolute_mouse", k_EInputSourceMode_AbsoluteMouse},
    {"os_mouse", k_EInputSourceMode_AbsoluteMouse},
};

// for digital actions: the button clicks the mouse
static const std::map<std::string, int> mouse_button_modes = {
    {"mouse_left", 0},
    {"mouse_right", 1},
    {"mouse_middle", 2},
};


void Steam_Controller::set_handles(std::map<std::string, std::map<std::string, std::pair<std::set<std::string>, std::string>>> action_sets)
{
    uint64 handle_num = 1;
    // the same action has the same handle in every set
    auto handle_of = [](std::map<std::string, uint64> &handles, const std::string &name, uint64 new_handle) {
        return handles.emplace(name, new_handle).first->second;
    };

    for (auto & set : action_sets) {
        ControllerActionSetHandle_t action_handle_num = handle_num;
        ++handle_num;

        action_handles[set.first] = action_handle_num;
        // a set with nothing bound can be activated too: its actions replace the previous set's
        Controller_Map &map = controller_maps[action_handle_num];
        for (auto & config_key : set.second) {
            if (config_key.first.empty()) continue;
            uint64 current_handle_num = handle_num;
            ++handle_num;

            // "mode" or "mode=options"
            const std::string &mode_text = config_key.second.second;
            const std::string mode_name = mode_text.substr(0, mode_text.find('='));
            auto input_mode = analog_input_modes.find(mode_name);

            bool recognized = false;
            for (auto & button_string : config_key.second.first) {
                auto digital = button_strings.find(button_string);
                if (digital != button_strings.end()) {
                    map.active_digital[handle_of(digital_action_handles, config_key.first, current_handle_num)].insert(digital->second);
                    recognized = true;
                } else {
                    auto analog = analog_strings.find(button_string);
                    if (analog != analog_strings.end()) {
                        enum EInputSourceMode source_mode;
                        if (analog->second == TRIGGER_LEFT || analog->second == TRIGGER_RIGHT) {
                            source_mode = k_EInputSourceMode_Trigger;
                        } else {
                            source_mode = k_EInputSourceMode_JoystickMove;
                        }

                        if (input_mode != analog_input_modes.end()) {
                            source_mode = input_mode->second;
                        }

                        auto &action = map.active_analog[handle_of(analog_action_handles, config_key.first, current_handle_num)];
                        action.first.insert(analog->second);
                        action.second = source_mode;
                        recognized = true;
                    } else {
                        PRINT_DEBUG("Did not recognize controller button %s", button_string.c_str());
                        continue;
                    }
                }
            }

            if (!recognized) {
                // Declared but not bound ("Jump=" or "Look==joystick_move"). Steam gives these a handle too, and some
                // games (Black Mesa) use no controller at all when an action they ask for has none.
                if (input_mode != analog_input_modes.end()) {
                    map.active_analog[handle_of(analog_action_handles, config_key.first, current_handle_num)].second = input_mode->second;
                } else {
                    map.active_digital[handle_of(digital_action_handles, config_key.first, current_handle_num)];
                }
            }

            const auto click = mouse_button_modes.find(mode_name);
            const auto digital_handle = digital_action_handles.find(config_key.first);
            if (click != mouse_button_modes.end() && digital_handle != digital_action_handles.end()) {
                map.mouse_buttons[digital_handle->second] = click->second;
            }

            auto analog_handle = analog_action_handles.find(config_key.first);
            if (input_mode != analog_input_modes.end() && input_mode->second == k_EInputSourceMode_AbsoluteMouse &&
                analog_handle != analog_action_handles.end()) {
                Controller_Mouse mouse{};
                mouse.os_mouse = mode_name == "os_mouse";
                if (mode_text.size() > mode_name.size()) parse_mouse_percent(mode_text.substr(mode_name.size() + 1), &mouse);
                map.mouse[analog_handle->second] = mouse;
            }
        }
    }
}


void Steam_Controller::background_rumble(Rumble_Thread_Data *data)
{
    while (true) {
        unsigned short left, right;
        unsigned int rumble_length_ms;
        int gamepad = -1;
        while (gamepad == -1) {
            std::unique_lock<std::mutex> lck(data->rumble_mutex);
            if (data->kill_rumble_thread) {
                return;
            }

            data->rumble_thread_cv.wait_for(lck, std::chrono::milliseconds(1000));
            if (data->kill_rumble_thread) {
                return;
            }

            for (int i = 0; i < GAMEPAD_COUNT; ++i) {
                if (data->data[i].new_data) {
                    left = data->data[i].left;
                    right = data->data[i].right;
                    rumble_length_ms = data->data[i].rumble_length_ms;
                    data->data[i].new_data = false;
                    if (data->data[i].last_left != left || data->data[i].last_right != right) {
                        gamepad = i;
                        data->data[i].last_left = left;
                        data->data[i].last_right = right;
                        break;
                    }
                }
            }
        }

        GamepadSetRumble((GAMEPAD_DEVICE)gamepad, ((float)left) / 65535.0f, ((float)right) / 65535.0f, rumble_length_ms);
    }
}

void Steam_Controller::steam_run_every_runcb(void *object)
{
    // PRINT_DEBUG_ENTRY();

    Steam_Controller *steam_controller = (Steam_Controller *)object;
    steam_controller->RunCallbacks();
}

// Origins: what a game shows for a binding ("Press A", a Cross glyph). The emulator reads an XInput pad, but reports the
// controller type settings name ([app::controller] type), and the origins, names and translations follow that type.
// Each family's origin for the same physical control, in kOriginKeys order (the order of EXboxOrigin, then the d-pad as
// a whole). Face buttons go by position, as Steam does: the bottom one is A, Cross, or B on a Switch controller.
constexpr int kOriginKeys = 29;
constexpr int kOriginFamilies = 5;
static const EInputActionOrigin kInputOrigins[kOriginFamilies][kOriginKeys] = {
    { // XBox360
        k_EInputActionOrigin_XBox360_A,
        k_EInputActionOrigin_XBox360_B,
        k_EInputActionOrigin_XBox360_X,
        k_EInputActionOrigin_XBox360_Y,
        k_EInputActionOrigin_XBox360_LeftBumper,
        k_EInputActionOrigin_XBox360_RightBumper,
        k_EInputActionOrigin_XBox360_Start,
        k_EInputActionOrigin_XBox360_Back,
        k_EInputActionOrigin_XBox360_LeftTrigger_Pull,
        k_EInputActionOrigin_XBox360_LeftTrigger_Click,
        k_EInputActionOrigin_XBox360_RightTrigger_Pull,
        k_EInputActionOrigin_XBox360_RightTrigger_Click,
        k_EInputActionOrigin_XBox360_LeftStick_Move,
        k_EInputActionOrigin_XBox360_LeftStick_Click,
        k_EInputActionOrigin_XBox360_LeftStick_DPadNorth,
        k_EInputActionOrigin_XBox360_LeftStick_DPadSouth,
        k_EInputActionOrigin_XBox360_LeftStick_DPadWest,
        k_EInputActionOrigin_XBox360_LeftStick_DPadEast,
        k_EInputActionOrigin_XBox360_RightStick_Move,
        k_EInputActionOrigin_XBox360_RightStick_Click,
        k_EInputActionOrigin_XBox360_RightStick_DPadNorth,
        k_EInputActionOrigin_XBox360_RightStick_DPadSouth,
        k_EInputActionOrigin_XBox360_RightStick_DPadWest,
        k_EInputActionOrigin_XBox360_RightStick_DPadEast,
        k_EInputActionOrigin_XBox360_DPad_North,
        k_EInputActionOrigin_XBox360_DPad_South,
        k_EInputActionOrigin_XBox360_DPad_West,
        k_EInputActionOrigin_XBox360_DPad_East,
        k_EInputActionOrigin_XBox360_DPad_Move,
    },
    { // XBoxOne
        k_EInputActionOrigin_XBoxOne_A,
        k_EInputActionOrigin_XBoxOne_B,
        k_EInputActionOrigin_XBoxOne_X,
        k_EInputActionOrigin_XBoxOne_Y,
        k_EInputActionOrigin_XBoxOne_LeftBumper,
        k_EInputActionOrigin_XBoxOne_RightBumper,
        k_EInputActionOrigin_XBoxOne_Menu,
        k_EInputActionOrigin_XBoxOne_View,
        k_EInputActionOrigin_XBoxOne_LeftTrigger_Pull,
        k_EInputActionOrigin_XBoxOne_LeftTrigger_Click,
        k_EInputActionOrigin_XBoxOne_RightTrigger_Pull,
        k_EInputActionOrigin_XBoxOne_RightTrigger_Click,
        k_EInputActionOrigin_XBoxOne_LeftStick_Move,
        k_EInputActionOrigin_XBoxOne_LeftStick_Click,
        k_EInputActionOrigin_XBoxOne_LeftStick_DPadNorth,
        k_EInputActionOrigin_XBoxOne_LeftStick_DPadSouth,
        k_EInputActionOrigin_XBoxOne_LeftStick_DPadWest,
        k_EInputActionOrigin_XBoxOne_LeftStick_DPadEast,
        k_EInputActionOrigin_XBoxOne_RightStick_Move,
        k_EInputActionOrigin_XBoxOne_RightStick_Click,
        k_EInputActionOrigin_XBoxOne_RightStick_DPadNorth,
        k_EInputActionOrigin_XBoxOne_RightStick_DPadSouth,
        k_EInputActionOrigin_XBoxOne_RightStick_DPadWest,
        k_EInputActionOrigin_XBoxOne_RightStick_DPadEast,
        k_EInputActionOrigin_XBoxOne_DPad_North,
        k_EInputActionOrigin_XBoxOne_DPad_South,
        k_EInputActionOrigin_XBoxOne_DPad_West,
        k_EInputActionOrigin_XBoxOne_DPad_East,
        k_EInputActionOrigin_XBoxOne_DPad_Move,
    },
    { // PS4
        k_EInputActionOrigin_PS4_X,
        k_EInputActionOrigin_PS4_Circle,
        k_EInputActionOrigin_PS4_Square,
        k_EInputActionOrigin_PS4_Triangle,
        k_EInputActionOrigin_PS4_LeftBumper,
        k_EInputActionOrigin_PS4_RightBumper,
        k_EInputActionOrigin_PS4_Options,
        k_EInputActionOrigin_PS4_Share,
        k_EInputActionOrigin_PS4_LeftTrigger_Pull,
        k_EInputActionOrigin_PS4_LeftTrigger_Click,
        k_EInputActionOrigin_PS4_RightTrigger_Pull,
        k_EInputActionOrigin_PS4_RightTrigger_Click,
        k_EInputActionOrigin_PS4_LeftStick_Move,
        k_EInputActionOrigin_PS4_LeftStick_Click,
        k_EInputActionOrigin_PS4_LeftStick_DPadNorth,
        k_EInputActionOrigin_PS4_LeftStick_DPadSouth,
        k_EInputActionOrigin_PS4_LeftStick_DPadWest,
        k_EInputActionOrigin_PS4_LeftStick_DPadEast,
        k_EInputActionOrigin_PS4_RightStick_Move,
        k_EInputActionOrigin_PS4_RightStick_Click,
        k_EInputActionOrigin_PS4_RightStick_DPadNorth,
        k_EInputActionOrigin_PS4_RightStick_DPadSouth,
        k_EInputActionOrigin_PS4_RightStick_DPadWest,
        k_EInputActionOrigin_PS4_RightStick_DPadEast,
        k_EInputActionOrigin_PS4_DPad_North,
        k_EInputActionOrigin_PS4_DPad_South,
        k_EInputActionOrigin_PS4_DPad_West,
        k_EInputActionOrigin_PS4_DPad_East,
        k_EInputActionOrigin_PS4_DPad_Move,
    },
    { // PS5
        k_EInputActionOrigin_PS5_X,
        k_EInputActionOrigin_PS5_Circle,
        k_EInputActionOrigin_PS5_Square,
        k_EInputActionOrigin_PS5_Triangle,
        k_EInputActionOrigin_PS5_LeftBumper,
        k_EInputActionOrigin_PS5_RightBumper,
        k_EInputActionOrigin_PS5_Option,
        k_EInputActionOrigin_PS5_Create,
        k_EInputActionOrigin_PS5_LeftTrigger_Pull,
        k_EInputActionOrigin_PS5_LeftTrigger_Click,
        k_EInputActionOrigin_PS5_RightTrigger_Pull,
        k_EInputActionOrigin_PS5_RightTrigger_Click,
        k_EInputActionOrigin_PS5_LeftStick_Move,
        k_EInputActionOrigin_PS5_LeftStick_Click,
        k_EInputActionOrigin_PS5_LeftStick_DPadNorth,
        k_EInputActionOrigin_PS5_LeftStick_DPadSouth,
        k_EInputActionOrigin_PS5_LeftStick_DPadWest,
        k_EInputActionOrigin_PS5_LeftStick_DPadEast,
        k_EInputActionOrigin_PS5_RightStick_Move,
        k_EInputActionOrigin_PS5_RightStick_Click,
        k_EInputActionOrigin_PS5_RightStick_DPadNorth,
        k_EInputActionOrigin_PS5_RightStick_DPadSouth,
        k_EInputActionOrigin_PS5_RightStick_DPadWest,
        k_EInputActionOrigin_PS5_RightStick_DPadEast,
        k_EInputActionOrigin_PS5_DPad_North,
        k_EInputActionOrigin_PS5_DPad_South,
        k_EInputActionOrigin_PS5_DPad_West,
        k_EInputActionOrigin_PS5_DPad_East,
        k_EInputActionOrigin_PS5_DPad_Move,
    },
    { // Switch
        k_EInputActionOrigin_Switch_B,
        k_EInputActionOrigin_Switch_A,
        k_EInputActionOrigin_Switch_Y,
        k_EInputActionOrigin_Switch_X,
        k_EInputActionOrigin_Switch_LeftBumper,
        k_EInputActionOrigin_Switch_RightBumper,
        k_EInputActionOrigin_Switch_Plus,
        k_EInputActionOrigin_Switch_Minus,
        k_EInputActionOrigin_Switch_LeftTrigger_Pull,
        k_EInputActionOrigin_Switch_LeftTrigger_Click,
        k_EInputActionOrigin_Switch_RightTrigger_Pull,
        k_EInputActionOrigin_Switch_RightTrigger_Click,
        k_EInputActionOrigin_Switch_LeftStick_Move,
        k_EInputActionOrigin_Switch_LeftStick_Click,
        k_EInputActionOrigin_Switch_LeftStick_DPadNorth,
        k_EInputActionOrigin_Switch_LeftStick_DPadSouth,
        k_EInputActionOrigin_Switch_LeftStick_DPadWest,
        k_EInputActionOrigin_Switch_LeftStick_DPadEast,
        k_EInputActionOrigin_Switch_RightStick_Move,
        k_EInputActionOrigin_Switch_RightStick_Click,
        k_EInputActionOrigin_Switch_RightStick_DPadNorth,
        k_EInputActionOrigin_Switch_RightStick_DPadSouth,
        k_EInputActionOrigin_Switch_RightStick_DPadWest,
        k_EInputActionOrigin_Switch_RightStick_DPadEast,
        k_EInputActionOrigin_Switch_DPad_North,
        k_EInputActionOrigin_Switch_DPad_South,
        k_EInputActionOrigin_Switch_DPad_West,
        k_EInputActionOrigin_Switch_DPad_East,
        k_EInputActionOrigin_Switch_DPad_Move,
    },
};
static const EControllerActionOrigin kControllerOrigins[kOriginFamilies][kOriginKeys] = {
    { // XBox360
        k_EControllerActionOrigin_XBox360_A,
        k_EControllerActionOrigin_XBox360_B,
        k_EControllerActionOrigin_XBox360_X,
        k_EControllerActionOrigin_XBox360_Y,
        k_EControllerActionOrigin_XBox360_LeftBumper,
        k_EControllerActionOrigin_XBox360_RightBumper,
        k_EControllerActionOrigin_XBox360_Start,
        k_EControllerActionOrigin_XBox360_Back,
        k_EControllerActionOrigin_XBox360_LeftTrigger_Pull,
        k_EControllerActionOrigin_XBox360_LeftTrigger_Click,
        k_EControllerActionOrigin_XBox360_RightTrigger_Pull,
        k_EControllerActionOrigin_XBox360_RightTrigger_Click,
        k_EControllerActionOrigin_XBox360_LeftStick_Move,
        k_EControllerActionOrigin_XBox360_LeftStick_Click,
        k_EControllerActionOrigin_XBox360_LeftStick_DPadNorth,
        k_EControllerActionOrigin_XBox360_LeftStick_DPadSouth,
        k_EControllerActionOrigin_XBox360_LeftStick_DPadWest,
        k_EControllerActionOrigin_XBox360_LeftStick_DPadEast,
        k_EControllerActionOrigin_XBox360_RightStick_Move,
        k_EControllerActionOrigin_XBox360_RightStick_Click,
        k_EControllerActionOrigin_XBox360_RightStick_DPadNorth,
        k_EControllerActionOrigin_XBox360_RightStick_DPadSouth,
        k_EControllerActionOrigin_XBox360_RightStick_DPadWest,
        k_EControllerActionOrigin_XBox360_RightStick_DPadEast,
        k_EControllerActionOrigin_XBox360_DPad_North,
        k_EControllerActionOrigin_XBox360_DPad_South,
        k_EControllerActionOrigin_XBox360_DPad_West,
        k_EControllerActionOrigin_XBox360_DPad_East,
        k_EControllerActionOrigin_XBox360_DPad_Move,
    },
    { // XBoxOne
        k_EControllerActionOrigin_XBoxOne_A,
        k_EControllerActionOrigin_XBoxOne_B,
        k_EControllerActionOrigin_XBoxOne_X,
        k_EControllerActionOrigin_XBoxOne_Y,
        k_EControllerActionOrigin_XBoxOne_LeftBumper,
        k_EControllerActionOrigin_XBoxOne_RightBumper,
        k_EControllerActionOrigin_XBoxOne_Menu,
        k_EControllerActionOrigin_XBoxOne_View,
        k_EControllerActionOrigin_XBoxOne_LeftTrigger_Pull,
        k_EControllerActionOrigin_XBoxOne_LeftTrigger_Click,
        k_EControllerActionOrigin_XBoxOne_RightTrigger_Pull,
        k_EControllerActionOrigin_XBoxOne_RightTrigger_Click,
        k_EControllerActionOrigin_XBoxOne_LeftStick_Move,
        k_EControllerActionOrigin_XBoxOne_LeftStick_Click,
        k_EControllerActionOrigin_XBoxOne_LeftStick_DPadNorth,
        k_EControllerActionOrigin_XBoxOne_LeftStick_DPadSouth,
        k_EControllerActionOrigin_XBoxOne_LeftStick_DPadWest,
        k_EControllerActionOrigin_XBoxOne_LeftStick_DPadEast,
        k_EControllerActionOrigin_XBoxOne_RightStick_Move,
        k_EControllerActionOrigin_XBoxOne_RightStick_Click,
        k_EControllerActionOrigin_XBoxOne_RightStick_DPadNorth,
        k_EControllerActionOrigin_XBoxOne_RightStick_DPadSouth,
        k_EControllerActionOrigin_XBoxOne_RightStick_DPadWest,
        k_EControllerActionOrigin_XBoxOne_RightStick_DPadEast,
        k_EControllerActionOrigin_XBoxOne_DPad_North,
        k_EControllerActionOrigin_XBoxOne_DPad_South,
        k_EControllerActionOrigin_XBoxOne_DPad_West,
        k_EControllerActionOrigin_XBoxOne_DPad_East,
        k_EControllerActionOrigin_XBoxOne_DPad_Move,
    },
    { // PS4
        k_EControllerActionOrigin_PS4_X,
        k_EControllerActionOrigin_PS4_Circle,
        k_EControllerActionOrigin_PS4_Square,
        k_EControllerActionOrigin_PS4_Triangle,
        k_EControllerActionOrigin_PS4_LeftBumper,
        k_EControllerActionOrigin_PS4_RightBumper,
        k_EControllerActionOrigin_PS4_Options,
        k_EControllerActionOrigin_PS4_Share,
        k_EControllerActionOrigin_PS4_LeftTrigger_Pull,
        k_EControllerActionOrigin_PS4_LeftTrigger_Click,
        k_EControllerActionOrigin_PS4_RightTrigger_Pull,
        k_EControllerActionOrigin_PS4_RightTrigger_Click,
        k_EControllerActionOrigin_PS4_LeftStick_Move,
        k_EControllerActionOrigin_PS4_LeftStick_Click,
        k_EControllerActionOrigin_PS4_LeftStick_DPadNorth,
        k_EControllerActionOrigin_PS4_LeftStick_DPadSouth,
        k_EControllerActionOrigin_PS4_LeftStick_DPadWest,
        k_EControllerActionOrigin_PS4_LeftStick_DPadEast,
        k_EControllerActionOrigin_PS4_RightStick_Move,
        k_EControllerActionOrigin_PS4_RightStick_Click,
        k_EControllerActionOrigin_PS4_RightStick_DPadNorth,
        k_EControllerActionOrigin_PS4_RightStick_DPadSouth,
        k_EControllerActionOrigin_PS4_RightStick_DPadWest,
        k_EControllerActionOrigin_PS4_RightStick_DPadEast,
        k_EControllerActionOrigin_PS4_DPad_North,
        k_EControllerActionOrigin_PS4_DPad_South,
        k_EControllerActionOrigin_PS4_DPad_West,
        k_EControllerActionOrigin_PS4_DPad_East,
        k_EControllerActionOrigin_PS4_DPad_Move,
    },
    { // PS5
        k_EControllerActionOrigin_PS5_X,
        k_EControllerActionOrigin_PS5_Circle,
        k_EControllerActionOrigin_PS5_Square,
        k_EControllerActionOrigin_PS5_Triangle,
        k_EControllerActionOrigin_PS5_LeftBumper,
        k_EControllerActionOrigin_PS5_RightBumper,
        k_EControllerActionOrigin_PS5_Option,
        k_EControllerActionOrigin_PS5_Create,
        k_EControllerActionOrigin_PS5_LeftTrigger_Pull,
        k_EControllerActionOrigin_PS5_LeftTrigger_Click,
        k_EControllerActionOrigin_PS5_RightTrigger_Pull,
        k_EControllerActionOrigin_PS5_RightTrigger_Click,
        k_EControllerActionOrigin_PS5_LeftStick_Move,
        k_EControllerActionOrigin_PS5_LeftStick_Click,
        k_EControllerActionOrigin_PS5_LeftStick_DPadNorth,
        k_EControllerActionOrigin_PS5_LeftStick_DPadSouth,
        k_EControllerActionOrigin_PS5_LeftStick_DPadWest,
        k_EControllerActionOrigin_PS5_LeftStick_DPadEast,
        k_EControllerActionOrigin_PS5_RightStick_Move,
        k_EControllerActionOrigin_PS5_RightStick_Click,
        k_EControllerActionOrigin_PS5_RightStick_DPadNorth,
        k_EControllerActionOrigin_PS5_RightStick_DPadSouth,
        k_EControllerActionOrigin_PS5_RightStick_DPadWest,
        k_EControllerActionOrigin_PS5_RightStick_DPadEast,
        k_EControllerActionOrigin_PS5_DPad_North,
        k_EControllerActionOrigin_PS5_DPad_South,
        k_EControllerActionOrigin_PS5_DPad_West,
        k_EControllerActionOrigin_PS5_DPad_East,
        k_EControllerActionOrigin_PS5_DPad_Move,
    },
    { // Switch
        k_EControllerActionOrigin_Switch_B,
        k_EControllerActionOrigin_Switch_A,
        k_EControllerActionOrigin_Switch_Y,
        k_EControllerActionOrigin_Switch_X,
        k_EControllerActionOrigin_Switch_LeftBumper,
        k_EControllerActionOrigin_Switch_RightBumper,
        k_EControllerActionOrigin_Switch_Plus,
        k_EControllerActionOrigin_Switch_Minus,
        k_EControllerActionOrigin_Switch_LeftTrigger_Pull,
        k_EControllerActionOrigin_Switch_LeftTrigger_Click,
        k_EControllerActionOrigin_Switch_RightTrigger_Pull,
        k_EControllerActionOrigin_Switch_RightTrigger_Click,
        k_EControllerActionOrigin_Switch_LeftStick_Move,
        k_EControllerActionOrigin_Switch_LeftStick_Click,
        k_EControllerActionOrigin_Switch_LeftStick_DPadNorth,
        k_EControllerActionOrigin_Switch_LeftStick_DPadSouth,
        k_EControllerActionOrigin_Switch_LeftStick_DPadWest,
        k_EControllerActionOrigin_Switch_LeftStick_DPadEast,
        k_EControllerActionOrigin_Switch_RightStick_Move,
        k_EControllerActionOrigin_Switch_RightStick_Click,
        k_EControllerActionOrigin_Switch_RightStick_DPadNorth,
        k_EControllerActionOrigin_Switch_RightStick_DPadSouth,
        k_EControllerActionOrigin_Switch_RightStick_DPadWest,
        k_EControllerActionOrigin_Switch_RightStick_DPadEast,
        k_EControllerActionOrigin_Switch_DPad_North,
        k_EControllerActionOrigin_Switch_DPad_South,
        k_EControllerActionOrigin_Switch_DPad_West,
        k_EControllerActionOrigin_Switch_DPad_East,
        k_EControllerActionOrigin_Switch_DPad_Move,
    },
};

// English names, as Steam's English client words them, in kOriginKeys order.
static const char *const kOriginNames[kOriginFamilies][kOriginKeys] = {
    { "A Button", "B Button", "X Button", "Y Button", "Left Bumper", "Right Bumper", "Start", "Back",
      "Left Trigger", "Left Trigger Click", "Right Trigger", "Right Trigger Click",
      "Left Stick", "Left Stick Click", "Left Stick Up", "Left Stick Down", "Left Stick Left", "Left Stick Right",
      "Right Stick", "Right Stick Click", "Right Stick Up", "Right Stick Down", "Right Stick Left", "Right Stick Right",
      "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "D-Pad" },
    { "A Button", "B Button", "X Button", "Y Button", "Left Bumper", "Right Bumper", "Menu", "View",
      "Left Trigger", "Left Trigger Click", "Right Trigger", "Right Trigger Click",
      "Left Stick", "Left Stick Click", "Left Stick Up", "Left Stick Down", "Left Stick Left", "Left Stick Right",
      "Right Stick", "Right Stick Click", "Right Stick Up", "Right Stick Down", "Right Stick Left", "Right Stick Right",
      "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "D-Pad" },
    { "Cross", "Circle", "Square", "Triangle", "L1", "R1", "Options", "Share",
      "L2", "L2 Click", "R2", "R2 Click",
      "Left Stick", "L3", "Left Stick Up", "Left Stick Down", "Left Stick Left", "Left Stick Right",
      "Right Stick", "R3", "Right Stick Up", "Right Stick Down", "Right Stick Left", "Right Stick Right",
      "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "D-Pad" },
    { "Cross", "Circle", "Square", "Triangle", "L1", "R1", "Options", "Create",
      "L2", "L2 Click", "R2", "R2 Click",
      "Left Stick", "L3", "Left Stick Up", "Left Stick Down", "Left Stick Left", "Left Stick Right",
      "Right Stick", "R3", "Right Stick Up", "Right Stick Down", "Right Stick Left", "Right Stick Right",
      "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "D-Pad" },
    { "B Button", "A Button", "Y Button", "X Button", "L", "R", "+", "-",
      "ZL", "ZL Click", "ZR", "ZR Click",
      "Left Stick", "Left Stick Click", "Left Stick Up", "Left Stick Down", "Left Stick Left", "Left Stick Right",
      "Right Stick", "Right Stick Click", "Right Stick Up", "Right Stick Down", "Right Stick Left", "Right Stick Right",
      "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "D-Pad" },
};

enum OriginKey {
    ORIGIN_A, ORIGIN_B, ORIGIN_X, ORIGIN_Y, ORIGIN_LB, ORIGIN_RB, ORIGIN_START, ORIGIN_BACK,
    ORIGIN_LT_PULL, ORIGIN_LT_CLICK, ORIGIN_RT_PULL, ORIGIN_RT_CLICK,
    ORIGIN_LS_MOVE, ORIGIN_LS_CLICK, ORIGIN_LS_N, ORIGIN_LS_S, ORIGIN_LS_W, ORIGIN_LS_E,
    ORIGIN_RS_MOVE, ORIGIN_RS_CLICK, ORIGIN_RS_N, ORIGIN_RS_S, ORIGIN_RS_W, ORIGIN_RS_E,
    ORIGIN_DPAD_N, ORIGIN_DPAD_S, ORIGIN_DPAD_W, ORIGIN_DPAD_E, ORIGIN_DPAD_MOVE,
};

// The row of a controller type; -1 for a type with no origins here (the Steam Controller, a generic pad).
static int origin_family(ESteamInputType type)
{
    switch (type) {
        case k_ESteamInputType_XBox360Controller: return 0;
        case k_ESteamInputType_XBoxOneController: return 1;
        case k_ESteamInputType_PS3Controller: // uses PS4 origins
        case k_ESteamInputType_PS4Controller: return 2;
        case k_ESteamInputType_PS5Controller: return 3;
        case k_ESteamInputType_SwitchProController: return 4;
        default: return -1;
    }
}

static int origin_key(EInputActionOrigin origin, int *family = nullptr)
{
    for (int f = 0; f < kOriginFamilies; ++f) {
        for (int k = 0; k < kOriginKeys; ++k) {
            if (kInputOrigins[f][k] == origin) {
                if (family) *family = f;
                return k;
            }
        }
    }
    return -1;
}

static int origin_key(EControllerActionOrigin origin, int *family = nullptr)
{
    for (int f = 0; f < kOriginFamilies; ++f) {
        for (int k = 0; k < kOriginKeys; ++k) {
            if (kControllerOrigins[f][k] == origin) {
                if (family) *family = f;
                return k;
            }
        }
    }
    return -1;
}

static EInputActionOrigin input_origin(int family, int key)
{
    if (family < 0 || key < 0) return k_EInputActionOrigin_None;
    return kInputOrigins[family][key];
}

static EControllerActionOrigin controller_origin(int family, int key)
{
    if (family < 0 || key < 0) return k_EControllerActionOrigin_None;
    return kControllerOrigins[family][key];
}

// The control an emulator button (a BUTTON_* or an analog source) is; -1 for none.
static int button_origin_key(int button)
{
    switch (button) {
        case BUTTON_A: return ORIGIN_A;
        case BUTTON_B: return ORIGIN_B;
        case BUTTON_X: return ORIGIN_X;
        case BUTTON_Y: return ORIGIN_Y;
        case BUTTON_LEFT_SHOULDER: return ORIGIN_LB;
        case BUTTON_RIGHT_SHOULDER: return ORIGIN_RB;
        case BUTTON_START: return ORIGIN_START;
        case BUTTON_BACK: return ORIGIN_BACK;
        case BUTTON_LTRIGGER: return ORIGIN_LT_CLICK;
        case BUTTON_RTRIGGER: return ORIGIN_RT_CLICK;
        case BUTTON_LEFT_THUMB: return ORIGIN_LS_CLICK;
        case BUTTON_RIGHT_THUMB: return ORIGIN_RS_CLICK;
        case BUTTON_STICK_LEFT_UP: return ORIGIN_LS_N;
        case BUTTON_STICK_LEFT_DOWN: return ORIGIN_LS_S;
        case BUTTON_STICK_LEFT_LEFT: return ORIGIN_LS_W;
        case BUTTON_STICK_LEFT_RIGHT: return ORIGIN_LS_E;
        case BUTTON_STICK_RIGHT_UP: return ORIGIN_RS_N;
        case BUTTON_STICK_RIGHT_DOWN: return ORIGIN_RS_S;
        case BUTTON_STICK_RIGHT_LEFT: return ORIGIN_RS_W;
        case BUTTON_STICK_RIGHT_RIGHT: return ORIGIN_RS_E;
        case BUTTON_DPAD_UP: return ORIGIN_DPAD_N;
        case BUTTON_DPAD_DOWN: return ORIGIN_DPAD_S;
        case BUTTON_DPAD_LEFT: return ORIGIN_DPAD_W;
        case BUTTON_DPAD_RIGHT: return ORIGIN_DPAD_E;
        default: return -1;
    }
}

static int analog_origin_key(int source)
{
    switch (source) {
        case TRIGGER_LEFT: return ORIGIN_LT_PULL;
        case TRIGGER_RIGHT: return ORIGIN_RT_PULL;
        case STICK_LEFT + JOY_ID_START: return ORIGIN_LS_MOVE;
        case STICK_RIGHT + JOY_ID_START: return ORIGIN_RS_MOVE;
        case STICK_DPAD + JOY_ID_START: return ORIGIN_DPAD_MOVE;
        default: return -1;
    }
}

// The controller type the emulator reports: settings' [app::controller] type, else an Xbox 360 controller.
static ESteamInputType reported_input_type(const class Settings *settings)
{
    const std::string &type = settings->controller_settings.controller_type_override;
    // Playstation
    if (type == "PS3") return k_ESteamInputType_PS3Controller;
    if (type == "PS4") return k_ESteamInputType_PS4Controller;
    if (type == "PS5") return k_ESteamInputType_PS5Controller;
    // Xbox
    if (type == "XBOX360") return k_ESteamInputType_XBox360Controller;
    if (type == "XBOXONE") return k_ESteamInputType_XBoxOneController;
    // Nintendo
    if (type == "SWITCH") return k_ESteamInputType_SwitchProController;
    return k_ESteamInputType_XBox360Controller;
}

Steam_Controller::Steam_Controller(class Settings *settings, class SteamCallResults *callback_results, class SteamCallBacks *callbacks, class RunEveryRunCB *run_every_runcb)
{
    this->settings = settings;
    this->callback_results = callback_results;
    this->callbacks = callbacks;
    this->run_every_runcb = run_every_runcb;

    set_handles(settings->controller_settings.action_sets);
    disabled = !settings->controller_settings.enabled && action_handles.empty();
    initialized = false;
    
    this->run_every_runcb->add(&Steam_Controller::steam_run_every_runcb, this);
}

Steam_Controller::~Steam_Controller()
{
    //TODO rm network callbacks
    //TODO rumble thread
    Shutdown();
    this->run_every_runcb->remove(&Steam_Controller::steam_run_every_runcb, this);
}

// The emulator sees the controllers as they are, whatever the game's own XInput is told.
static void update_gamepads()
{
    Xinput_Guard_Own_Read own_read;
    GamepadUpdate();
}

// The game read an action that has something bound: with hide_xinput it doesn't get that controller through XInput too.
void Steam_Controller::action_read(ControllerHandle_t controllerHandle)
{
    if (!settings->controller_settings.hide_xinput) return;
    xinput_guard_action_read(static_cast<unsigned int>(controllerHandle - 1));
}

// Init and Shutdown must be called when starting/ending use of this interface
bool Steam_Controller::Init(bool bExplicitlyCallRunFrame)
{
    PRINT_DEBUG("%u", bExplicitlyCallRunFrame);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled || initialized) {
        return true;
    }

    GamepadInit();
    update_gamepads();

    for (int i = 1; i < 5; ++i) {
        struct Controller_Action cont_action(i);
        //Activate the first action set that has something bound.
        //TODO: check exactly what decides which gets activated by default
        auto first_set = std::find_if(action_handles.begin(), action_handles.end(), [this](const auto &set) {
            return controller_maps[set.second].has_bindings();
        });
        if (first_set == action_handles.end()) first_set = action_handles.begin();
        if (first_set != action_handles.end()) {
            cont_action.activate_action_set(first_set->second, controller_maps);
        }

        controllers.insert(std::pair<ControllerHandle_t, struct Controller_Action>(i, cont_action));
    }

    rumble_thread_data = new Rumble_Thread_Data();
    background_rumble_thread = std::thread(background_rumble, rumble_thread_data);

    initialized = true;
    explicitly_call_run_frame = bExplicitlyCallRunFrame;
    return true;
}

bool Steam_Controller::Init( const char *pchAbsolutePathToControllerConfigVDF )
{
    PRINT_DEBUG("old");
    return Init();
}

bool Steam_Controller::Init()
{
    PRINT_DEBUG("(void)");
    return Init(false);
}

bool Steam_Controller::Shutdown()
{
    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled || !initialized) {
        return true;
    }

    release_mouse_buttons({});
    mouse_buttons_down.clear();
    last_mouse_frame = {};
    controllers = std::map<ControllerHandle_t, struct Controller_Action>();
    rumble_thread_data->rumble_mutex.lock();
    rumble_thread_data->kill_rumble_thread = true;
    rumble_thread_data->rumble_mutex.unlock();
    rumble_thread_data->rumble_thread_cv.notify_one();
    background_rumble_thread.join();
    delete rumble_thread_data;
    rumble_thread_data = nullptr;
    GamepadShutdown();
    initialized = false;
    reported_devices = 0;
    reported_configs = 0;
    return true;
}

void Steam_Controller::SetOverrideMode( const char *pchMode )
{
    PRINT_DEBUG_TODO();
}

// Set the absolute path to the Input Action Manifest file containing the in-game actions
// and file paths to the official configurations. Used in games that bundle Steam Input
// configurations inside of the game depot instead of using the Steam Workshop
bool Steam_Controller::SetInputActionManifestFilePath( const char *pchInputActionManifestAbsolutePath )
{
    PRINT_DEBUG("%s", pchInputActionManifestAbsolutePath ? pchInputActionManifestAbsolutePath : "(null)");
    // The actions come from steam_settings/controller, not from this file. Report it as accepted when those actions are
    // there: some games stop setting up Steam Input when this fails.
    return pchInputActionManifestAbsolutePath && !disabled && !action_handles.empty();
}

bool Steam_Controller::BWaitForData( bool bWaitForever, uint32 unTimeout )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return false;
}

// Returns true if new data has been received since the last time action data was accessed
// via GetDigitalActionData or GetAnalogActionData. The game will still need to call
// SteamInput()->RunFrame() or SteamAPI_RunCallbacks() before this to update the data stream
bool Steam_Controller::BNewDataAvailable()
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return false;
}

// Enable SteamInputDeviceConnected_t and SteamInputDeviceDisconnected_t callbacks.
// Each controller that is already connected will generate a device connected
// callback when you enable them
void Steam_Controller::EnableDeviceCallbacks()
{
    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled) {
        return;
    }

    device_callbacks = true;
    report_device_changes();
}

// Posts SteamInputDeviceConnected_t (once EnableDeviceCallbacks() was called) for each gamepad that connected since the
// game last heard about it and SteamInputDeviceDisconnected_t for each one that went away, and
// SteamInputConfigurationLoaded_t once for each connected gamepad, as Steam does.
// Some games (No Man's Sky) only use a controller after its connected callback.
void Steam_Controller::report_device_changes()
{
    if (disabled || !initialized) {
        return;
    }

    for (int i = GAMEPAD_0; i <= GAMEPAD_3; ++i) {
        const unsigned int bit = 1u << i;
        const bool connected = GamepadIsConnected((GAMEPAD_DEVICE)i) != GAMEPAD_FALSE;
        const InputHandle_t handle = (InputHandle_t)i + 1;

        if (device_callbacks && connected != ((reported_devices & bit) != 0)) {
            if (connected) {
                PRINT_DEBUG("gamepad %i connected", i);
                reported_devices |= bit;

                SteamInputDeviceConnected_t data{};
                data.m_ulConnectedDeviceHandle = handle;
                callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));
            } else {
                PRINT_DEBUG("gamepad %i disconnected", i);
                reported_devices &= ~bit;

                SteamInputDeviceDisconnected_t data{};
                data.m_ulDisconnectedDeviceHandle = handle;
                callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));
            }
        }

        if (!connected) {
            reported_configs &= ~bit;
        } else if (!(reported_configs & bit)) {
            reported_configs |= bit;

            SteamInputConfigurationLoaded_t config{};
            config.m_unAppID = settings->get_local_game_id().AppID();
            config.m_ulDeviceHandle = handle;
            config.m_ulMappingCreator = settings->get_local_steam_id();
            config.m_unMajorRevision = 0;
            config.m_unMinorRevision = 0;
            config.m_bUsesSteamInputAPI = !action_handles.empty();
            config.m_bUsesGamepadAPI = false;
            callbacks->addCBResult(config.k_iCallback, &config, sizeof(config));
        }
    }
}

// Enable SteamInputActionEvent_t callbacks. Directly calls your callback function
// for lower latency than standard Steam callbacks. Supports one callback at a time.
// Note: this is called within either SteamInput()->RunFrame or by SteamAPI_RunCallbacks
void Steam_Controller::EnableActionEventCallbacks( SteamInputActionEventCallbackPointer pCallback )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return;
}

// Synchronize API state with the latest Steam Controller inputs available. This
// is performed automatically by SteamAPI_RunCallbacks, but for the absolute lowest
// possible latency, you call this directly before reading controller state.
void Steam_Controller::RunFrame(bool bReservedValue)
{
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled || !initialized) {
        return;
    }
    PRINT_DEBUG_ENTRY();

    update_gamepads();
    report_device_changes();
    move_mouse_actions();
    click_mouse_actions();
}

// Whether any of the buttons is pressed: a gamepad button, or a trigger or stick used as one.
static bool buttons_pressed(GAMEPAD_DEVICE device, const std::set<int> &buttons)
{
    for (auto button : buttons) {
        bool pressed = false;
        if (button < BUTTON_COUNT) {
            pressed = GamepadButtonDown(device, (GAMEPAD_BUTTON)button);
        } else {
            switch (button) {
                case BUTTON_LTRIGGER:
                    pressed = GamepadTriggerLength(device, TRIGGER_LEFT) > 0.8;
                    break;
                case BUTTON_RTRIGGER:
                    pressed = GamepadTriggerLength(device, TRIGGER_RIGHT) > 0.8;
                    break;
                case BUTTON_STICK_LEFT_UP:
                case BUTTON_STICK_LEFT_DOWN:
                case BUTTON_STICK_LEFT_LEFT:
                case BUTTON_STICK_LEFT_RIGHT: {
                    float x = 0, y = 0, len = GamepadStickLength(device, STICK_LEFT);
                    GamepadStickNormXY(device, STICK_LEFT, &x, &y);
                    x *= len;
                    y *= len;
                    if (button == BUTTON_STICK_LEFT_UP) pressed = y > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_LEFT_DOWN) pressed = y < -DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_LEFT_RIGHT) pressed = x > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_LEFT_LEFT) pressed = x < -DEADZONE_BUTTON_STICK;
                    break;
                }
                case BUTTON_STICK_RIGHT_UP:
                case BUTTON_STICK_RIGHT_DOWN:
                case BUTTON_STICK_RIGHT_LEFT:
                case BUTTON_STICK_RIGHT_RIGHT: {
                    float x = 0, y = 0, len = GamepadStickLength(device, STICK_RIGHT);
                    GamepadStickNormXY(device, STICK_RIGHT, &x, &y);
                    x *= len;
                    y *= len;
                    if (button == BUTTON_STICK_RIGHT_UP) pressed = y > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_RIGHT_DOWN) pressed = y < -DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_RIGHT_RIGHT) pressed = x > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_RIGHT_LEFT) pressed = x < -DEADZONE_BUTTON_STICK;
                    break;
                }
                default:
                    break;
            }
        }

        if (pressed) return true;
    }

    return false;
}

// The position of a stick or the d-pad, -1..1 on each axis, up and right positive.
static void stick_position(GAMEPAD_DEVICE device, int source, float *x, float *y)
{
    *x = *y = 0;
    const int joystick_id = source - JOY_ID_START;
    if (joystick_id == STICK_DPAD) {
        const int mov_y = (int)GamepadButtonDown(device, BUTTON_DPAD_UP) - (int)GamepadButtonDown(device, BUTTON_DPAD_DOWN);
        const int mov_x = (int)GamepadButtonDown(device, BUTTON_DPAD_RIGHT) - (int)GamepadButtonDown(device, BUTTON_DPAD_LEFT);
        if (mov_y || mov_x) {
            const float length = 1.0f / std::sqrt(static_cast<float>(mov_x * mov_x + mov_y * mov_y));
            *x = mov_x * length;
            *y = mov_y * length;
        }
    } else {
        GamepadStickNormXY(device, (GAMEPAD_STICK) joystick_id, x, y);
        const float length = GamepadStickLength(device, (GAMEPAD_STICK) joystick_id);
        *x *= length;
        *y *= length;
    }
}

// Steam moves the pointer and clicks only for the game in front.
static bool game_in_front()
{
#if defined(__WINDOWS__)
    DWORD process = 0;
    HWND window = GetForegroundWindow();
    return window && GetWindowThreadProcessId(window, &process) && process == GetCurrentProcessId();
#else
    return false;
#endif
}

// Whether the click was sent.
static bool click_os_mouse(int button, bool down)
{
#if defined(__WINDOWS__)
    static const DWORD flags[][2] = {
        {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_LEFTDOWN},
        {MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_RIGHTDOWN},
        {MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_MIDDLEDOWN},
    };
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flags[button][down];
    return SendInput(1, &input, sizeof(input)) == 1;
#else
    return false;
#endif
}

static void move_os_mouse(int x, int y)
{
#if defined(__WINDOWS__)
    if (!game_in_front()) return;

    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = x;
    input.mi.dy = y;
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &input, sizeof(input));
#endif
}

// A mouse action gives the game movement, not a position: how far a stick moved the mouse since the game last asked,
// by the time that passed, so the speed doesn't depend on the frame rate. Down is positive, as with a mouse.
void Steam_Controller::move_mouse_actions()
{
    const auto now = std::chrono::steady_clock::now();
    const bool first = last_mouse_frame == std::chrono::steady_clock::time_point{};
    const float seconds = first ? 0 : std::min(MOUSE_MAX_SECONDS, std::chrono::duration<float>(now - last_mouse_frame).count());
    last_mouse_frame = now;

    for (auto &controller : controllers) {
        const GAMEPAD_DEVICE device = (GAMEPAD_DEVICE)(controller.first - 1);
        auto &action = controller.second;
        for (const auto &mouse : action.active_map.mouse) {
            auto &movement = action.mouse_movement[mouse.first];
            float x = 0, y = 0;
            const auto sources = action.analog_id(mouse.first);
            if (sources && GamepadIsConnected(device)) {
                for (auto source : sources->first) {
                    if (source >= JOY_ID_START) stick_position(device, source, &x, &y);
                    if (x || y) break;
                }
            }

            x *= MOUSE_STICK_SPEED * mouse.second.percent_x / 100.0f * seconds;
            y *= -MOUSE_STICK_SPEED * mouse.second.percent_y / 100.0f * seconds;
            if (mouse.second.os_mouse) {
                // whole pixels now, the rest later
                movement.pending_x += x;
                movement.pending_y += y;
                const int whole_x = static_cast<int>(movement.pending_x);
                const int whole_y = static_cast<int>(movement.pending_y);
                movement.pending_x -= whole_x;
                movement.pending_y -= whole_y;
                if (whole_x || whole_y) move_os_mouse(whole_x, whole_y);
                continue;
            }

            if (movement.pending_seconds + seconds > MOUSE_MAX_SECONDS) {
                const float keep = movement.pending_seconds > 0 ? (MOUSE_MAX_SECONDS - seconds) / movement.pending_seconds : 0;
                movement.pending_x *= keep;
                movement.pending_y *= keep;
                movement.pending_seconds *= keep;
            }
            movement.pending_x += x;
            movement.pending_y += y;
            movement.pending_seconds += seconds;
        }
    }
}

// Releases the mouse buttons no controller holds any more. One that couldn't be released is tried again.
void Steam_Controller::release_mouse_buttons(const std::set<int> &keep)
{
    for (auto down = mouse_buttons_down.begin(); down != mouse_buttons_down.end();) {
        if (!keep.count(*down) && click_os_mouse(*down, false)) {
            down = mouse_buttons_down.erase(down);
        } else {
            ++down;
        }
    }
}

// The buttons that click. A button already held when its action set comes into use, or when the game comes to the front,
// doesn't click until it is pressed again. A click ends with the set that made it, and when the game leaves the front.
void Steam_Controller::click_mouse_actions()
{
    const bool in_front = game_in_front();
    std::set<int> keep{};
    for (auto &controller : controllers) {
        const GAMEPAD_DEVICE device = (GAMEPAD_DEVICE)(controller.first - 1);
        auto &action = controller.second;
        const bool new_set = action.mouse_buttons_set != action.active_set;
        action.mouse_buttons_set = action.active_set;

        std::set<ControllerDigitalActionHandle_t> held{};
        std::set<int> down{};
        for (const auto &click : action.active_map.mouse_buttons) {
            const auto buttons = action.button_id(click.first);
            if (!buttons || !GamepadIsConnected(device) || !buttons_pressed(device, *buttons)) continue;

            held.insert(click.first);
            if (new_set || !in_front) continue;
            if (action.mouse_buttons_down.count(click.second) || !action.mouse_buttons_held.count(click.first)) down.insert(click.second);
        }
        keep.insert(down.begin(), down.end());
        action.mouse_buttons_down = std::move(down);
        action.mouse_buttons_held = std::move(held);
    }

    release_mouse_buttons(keep);
    for (const int button : keep) {
        if (!mouse_buttons_down.count(button) && click_os_mouse(button, true)) mouse_buttons_down.insert(button);
    }
}

void Steam_Controller::RunFrame()
{
    RunFrame(true);
}

bool Steam_Controller::GetControllerState( uint32 unControllerIndex, SteamControllerState001_t *pState )
{
    PRINT_DEBUG_TODO();
    return false;
}

// Enumerate currently connected controllers
// handlesOut should point to a STEAM_CONTROLLER_MAX_COUNT sized array of ControllerHandle_t handles
// Returns the number of handles written to handlesOut
int Steam_Controller::GetConnectedControllers( ControllerHandle_t *handlesOut )
{
    PRINT_DEBUG_ENTRY();
    if (!handlesOut) return 0;
    if (disabled) {
        return 0;
    }

    int count = 0;
    if (GamepadIsConnected(GAMEPAD_0)) {*handlesOut = GAMEPAD_0 + 1; ++handlesOut; ++count;};
    if (GamepadIsConnected(GAMEPAD_1)) {*handlesOut = GAMEPAD_1 + 1; ++handlesOut; ++count;};
    if (GamepadIsConnected(GAMEPAD_2)) {*handlesOut = GAMEPAD_2 + 1; ++handlesOut; ++count;};
    if (GamepadIsConnected(GAMEPAD_3)) {*handlesOut = GAMEPAD_3 + 1; ++handlesOut; ++count;};

    PRINT_DEBUG("returned %i connected controllers", count);
    return count;
}


// Invokes the Steam overlay and brings up the binding screen
// Returns false is overlay is disabled / unavailable, or the user is not in Big Picture mode
bool Steam_Controller::ShowBindingPanel( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG_TODO();
    return false;
}


// ACTION SETS
// Lookup the handle for an Action Set. Best to do this once on startup, and store the handles for all future API calls.
ControllerActionSetHandle_t Steam_Controller::GetActionSetHandle( const char *pszActionSetName )
{
    PRINT_DEBUG("%s", pszActionSetName);
    if (!pszActionSetName) return 0;
    std::string upper_action_name(pszActionSetName);
    std::transform(upper_action_name.begin(), upper_action_name.end(), upper_action_name.begin(),[](unsigned char c){ return std::toupper(c); });

    auto set_handle = action_handles.find(upper_action_name);
    if (set_handle == action_handles.end()) return 0;

    PRINT_DEBUG("%s ret %llu", pszActionSetName, set_handle->second);
    return set_handle->second;
}


// Reconfigure the controller to use the specified action set (ie 'Menu', 'Walk' or 'Drive')
// This is cheap, and can be safely called repeatedly. It's often easier to repeatedly call it in
// your state loops, instead of trying to place it in all of your state transitions.
void Steam_Controller::ActivateActionSet( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetHandle )
{
    PRINT_DEBUG("%llu %llu", controllerHandle, actionSetHandle);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (controllerHandle == STEAM_CONTROLLER_HANDLE_ALL_CONTROLLERS) {
        for (auto & c: controllers) {
            c.second.activate_action_set(actionSetHandle, controller_maps);
        }
    }

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return;

    controller->second.activate_action_set(actionSetHandle, controller_maps);
}

ControllerActionSetHandle_t Steam_Controller::GetCurrentActionSet( ControllerHandle_t controllerHandle )
{
    //TODO: should return zero if no action set specifically activated with ActivateActionSet
    PRINT_DEBUG("%llu", controllerHandle);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return 0;

    return controller->second.active_set;
}


void Steam_Controller::ActivateActionSetLayer( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetLayerHandle )
{
    PRINT_DEBUG_TODO();
}

void Steam_Controller::DeactivateActionSetLayer( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetLayerHandle )
{
    PRINT_DEBUG_TODO();
}

void Steam_Controller::DeactivateAllActionSetLayers( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG_TODO();
}

int Steam_Controller::GetActiveActionSetLayers( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t *handlesOut )
{
    PRINT_DEBUG_TODO();
    return 0;
}



// ACTIONS
// Lookup the handle for a digital action. Best to do this once on startup, and store the handles for all future API calls.
ControllerDigitalActionHandle_t Steam_Controller::GetDigitalActionHandle( const char *pszActionName )
{
    PRINT_DEBUG("%s", pszActionName);
    if (!pszActionName) return 0;
    std::string upper_action_name(pszActionName);
    std::transform(upper_action_name.begin(), upper_action_name.end(), upper_action_name.begin(),[](unsigned char c){ return std::toupper(c); });

    auto handle = digital_action_handles.find(upper_action_name);
    if (handle == digital_action_handles.end()) {
        //apparently GetDigitalActionHandle also works with analog handles
        handle = analog_action_handles.find(upper_action_name);
        if (handle == analog_action_handles.end()) return 0;
    }

    PRINT_DEBUG("%s ret %llu", pszActionName, handle->second);
    return handle->second;
}


// Returns the current state of the supplied digital game action
ControllerDigitalActionData_t Steam_Controller::GetDigitalActionData( ControllerHandle_t controllerHandle, ControllerDigitalActionHandle_t digitalActionHandle )
{
    PRINT_DEBUG("%llu %llu", controllerHandle, digitalActionHandle);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    ControllerDigitalActionData_t digitalData;
    digitalData.bActive = false;
    digitalData.bState = false;

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return digitalData;

    // active: the action is in the set in use, with or without a button
    const std::set<int> *buttons = controller->second.button_id(digitalActionHandle);
    if (!buttons) return digitalData;
    digitalData.bActive = true;
    if (!buttons->empty()) action_read(controllerHandle);

    GAMEPAD_DEVICE device = (GAMEPAD_DEVICE)(controllerHandle - 1);

    digitalData.bState = buttons_pressed(device, *buttons);
    return digitalData;
}


// Get the origin(s) for a digital action within an action set. Returns the number of origins supplied in originsOut. Use this to display the appropriate on-screen prompt for the action.
// originsOut should point to a STEAM_CONTROLLER_MAX_ORIGINS sized array of EControllerActionOrigin handles
int Steam_Controller::GetDigitalActionOrigins( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetHandle, ControllerDigitalActionHandle_t digitalActionHandle, EControllerActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    EInputActionOrigin origins[STEAM_CONTROLLER_MAX_ORIGINS];
    int ret = GetDigitalActionOrigins(controllerHandle, actionSetHandle, digitalActionHandle, origins );
    for (int i = 0; i < ret; ++i) {
        int family = -1;
        const int key = origin_key(origins[i], &family);
        originsOut[i] = controller_origin(family, key);
    }

    return ret;
}

int Steam_Controller::GetDigitalActionOrigins( InputHandle_t inputHandle, InputActionSetHandle_t actionSetHandle, InputDigitalActionHandle_t digitalActionHandle, EInputActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    auto controller = controllers.find(inputHandle);
    if (controller == controllers.end()) return 0;

    auto map = controller_maps.find(actionSetHandle);
    if (map == controller_maps.end()) return 0;

    auto a = map->second.active_digital.find(digitalActionHandle);
    if (a == map->second.active_digital.end()) return 0;

    const int family = origin_family(reported_input_type(settings));
    int count = 0;
    for (auto button: a->second) {
        originsOut[count] = input_origin(family, button_origin_key(button));
        PRINT_DEBUG("origin %d for button %d", (int)originsOut[count], button);
        ++count;
        if (count >= STEAM_INPUT_MAX_ORIGINS) {
            break;
        }
    }

    return count;
}

// Returns a localized string (from Steam's language setting) for the user-facing action name corresponding to the specified handle
const char* Steam_Controller::GetStringForDigitalActionName( InputDigitalActionHandle_t eActionHandle )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return "Button String";
}

// Lookup the handle for an analog action. Best to do this once on startup, and store the handles for all future API calls.
ControllerAnalogActionHandle_t Steam_Controller::GetAnalogActionHandle( const char *pszActionName )
{
    PRINT_DEBUG("%s", pszActionName);
    if (!pszActionName) return 0;
    std::string upper_action_name(pszActionName);
    std::transform(upper_action_name.begin(), upper_action_name.end(), upper_action_name.begin(),[](unsigned char c){ return std::toupper(c); });

    auto handle = analog_action_handles.find(upper_action_name);
    if (handle == analog_action_handles.end()) return 0;

    return handle->second;
}


// Returns the current state of these supplied analog game action
ControllerAnalogActionData_t Steam_Controller::GetAnalogActionData( ControllerHandle_t controllerHandle, ControllerAnalogActionHandle_t analogActionHandle )
{
    PRINT_DEBUG("%llu %llu", controllerHandle, analogActionHandle);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    GAMEPAD_DEVICE device = (GAMEPAD_DEVICE)(controllerHandle - 1);

    ControllerAnalogActionData_t data;
    data.eMode = k_EInputSourceMode_None;
    data.x = data.y = 0;
    data.bActive = false;

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return data;

    const auto analog = controller->second.analog_id(analogActionHandle);
    if (!analog) return data;
    if (!analog->first.empty()) action_read(controllerHandle);

    data.bActive = true;
    data.eMode = analog->second;

    auto mouse = controller->second.active_map.mouse.find(analogActionHandle);
    if (mouse != controller->second.active_map.mouse.end()) {
        // the game gets an os_mouse action's movement from the pointer
        if (mouse->second.os_mouse) return data;
        auto &movement = controller->second.mouse_movement[analogActionHandle];
        if (movement.pending_seconds > 0) {
            movement.x = movement.pending_x;
            movement.y = movement.pending_y;
            movement.pending_x = movement.pending_y = movement.pending_seconds = 0;
        }
        data.x = movement.x;
        data.y = movement.y;
        return data;
    }

    for (auto a : analog->first) {
        if (a >= JOY_ID_START) {
            stick_position(device, a, &data.x, &data.y);
        } else {
            data.x = GamepadTriggerLength(device, (GAMEPAD_TRIGGER) a);
        }

        if (data.x || data.y) {
            break;
        }
    }

    return data;
}


// Get the origin(s) for an analog action within an action set. Returns the number of origins supplied in originsOut. Use this to display the appropriate on-screen prompt for the action.
// originsOut should point to a STEAM_CONTROLLER_MAX_ORIGINS sized array of EControllerActionOrigin handles
int Steam_Controller::GetAnalogActionOrigins( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetHandle, ControllerAnalogActionHandle_t analogActionHandle, EControllerActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    EInputActionOrigin origins[STEAM_CONTROLLER_MAX_ORIGINS];
    int ret = GetAnalogActionOrigins(controllerHandle, actionSetHandle, analogActionHandle, origins );
    for (int i = 0; i < ret; ++i) {
        int family = -1;
        const int key = origin_key(origins[i], &family);
        originsOut[i] = controller_origin(family, key);
    }

    return ret;
}

int Steam_Controller::GetAnalogActionOrigins( InputHandle_t inputHandle, InputActionSetHandle_t actionSetHandle, InputAnalogActionHandle_t analogActionHandle, EInputActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    auto controller = controllers.find(inputHandle);
    if (controller == controllers.end()) return 0;

    auto map = controller_maps.find(actionSetHandle);
    if (map == controller_maps.end()) return 0;

    auto a = map->second.active_analog.find(analogActionHandle);
    if (a == map->second.active_analog.end()) return 0;

    const int family = origin_family(reported_input_type(settings));
    int count = 0;
    for (auto b: a->second.first) {
        originsOut[count] = input_origin(family, analog_origin_key(b));
        PRINT_DEBUG("origin %d for source %d", (int)originsOut[count], b);
        ++count;
        if (count >= STEAM_INPUT_MAX_ORIGINS) {
            break;
        }
    }

    return count;
}

    
void Steam_Controller::StopAnalogActionMomentum( ControllerHandle_t controllerHandle, ControllerAnalogActionHandle_t eAction )
{
    PRINT_DEBUG("%llu %llu", controllerHandle, eAction);
}


// Trigger a haptic pulse on a controller
void Steam_Controller::TriggerHapticPulse( ControllerHandle_t controllerHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec )
{
    PRINT_DEBUG_TODO();
}

// Trigger a haptic pulse on a controller
void Steam_Controller::Legacy_TriggerHapticPulse( InputHandle_t inputHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec )
{
    PRINT_DEBUG_TODO();
    TriggerHapticPulse(inputHandle, eTargetPad, usDurationMicroSec );
}

void Steam_Controller::TriggerHapticPulse( uint32 unControllerIndex, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec )
{
    PRINT_DEBUG("old");
    TriggerHapticPulse(unControllerIndex, eTargetPad, usDurationMicroSec );
}

// Trigger a pulse with a duty cycle of usDurationMicroSec / usOffMicroSec, unRepeat times.
// nFlags is currently unused and reserved for future use.
void Steam_Controller::TriggerRepeatedHapticPulse( ControllerHandle_t controllerHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec, unsigned short usOffMicroSec, unsigned short unRepeat, unsigned int nFlags )
{
    PRINT_DEBUG_TODO();
}

void Steam_Controller::Legacy_TriggerRepeatedHapticPulse( InputHandle_t inputHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec, unsigned short usOffMicroSec, unsigned short unRepeat, unsigned int nFlags )
{
    PRINT_DEBUG_TODO();
    TriggerRepeatedHapticPulse(inputHandle, eTargetPad, usDurationMicroSec, usOffMicroSec, unRepeat, nFlags);
}


// Send a haptic pulse, works on Steam Deck and Steam Controller devices
void Steam_Controller::TriggerSimpleHapticEvent( InputHandle_t inputHandle, EControllerHapticLocation eHapticLocation, uint8 nIntensity, char nGainDB, uint8 nOtherIntensity, char nOtherGainDB )
{
    PRINT_DEBUG_TODO();
}

// Tigger a vibration event on supported controllers.  
void Steam_Controller::TriggerVibration( ControllerHandle_t controllerHandle, unsigned short usLeftSpeed, unsigned short usRightSpeed )
{
    PRINT_DEBUG("%hu %hu", usLeftSpeed, usRightSpeed);
    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return;

    unsigned int rumble_length_ms = 0;

#if defined(__linux__)
    //FIXME: shadow of the tomb raider on linux doesn't seem to turn off the rumble so I made it expire after 100ms. Need to check if this is how linux steam actually behaves.
    rumble_length_ms = 100;
#endif

    unsigned gamepad_device = static_cast<unsigned int>(controllerHandle - 1);
    if (gamepad_device > GAMEPAD_COUNT) return;
    rumble_thread_data->rumble_mutex.lock();
    rumble_thread_data->data[gamepad_device].new_data = true;
    rumble_thread_data->data[gamepad_device].left = usLeftSpeed;
    rumble_thread_data->data[gamepad_device].right = usRightSpeed;
    rumble_thread_data->data[gamepad_device].rumble_length_ms = rumble_length_ms;
    rumble_thread_data->rumble_mutex.unlock();
    rumble_thread_data->rumble_thread_cv.notify_one();
}

// Trigger a vibration event on supported controllers including Xbox trigger impulse rumble - Steam will translate these commands into haptic pulses for Steam Controllers
void Steam_Controller::TriggerVibrationExtended( InputHandle_t inputHandle, unsigned short usLeftSpeed, unsigned short usRightSpeed, unsigned short usLeftTriggerSpeed, unsigned short usRightTriggerSpeed )
{
    PRINT_DEBUG_TODO();
    TriggerVibration(inputHandle, usLeftSpeed, usRightSpeed);
    //TODO trigger impulse rumbles
}

// Set the controller LED color on supported controllers.  
void Steam_Controller::SetLEDColor( ControllerHandle_t controllerHandle, uint8 nColorR, uint8 nColorG, uint8 nColorB, unsigned int nFlags )
{
    PRINT_DEBUG_TODO();
}


// Returns the associated gamepad index for the specified controller, if emulating a gamepad
int Steam_Controller::GetGamepadIndexForController( ControllerHandle_t ulControllerHandle )
{
    PRINT_DEBUG_ENTRY();
    auto controller = controllers.find(ulControllerHandle);
    if (controller == controllers.end()) return -1;

    return static_cast<int>(ulControllerHandle) - 1;
}


// Returns the associated controller handle for the specified emulated gamepad
ControllerHandle_t Steam_Controller::GetControllerForGamepadIndex( int nIndex )
{
    PRINT_DEBUG("%i", nIndex);
    ControllerHandle_t out = nIndex + 1;
    auto controller = controllers.find(out);
    if (controller == controllers.end()) return 0;
    return out;
}


// Returns raw motion data from the specified controller
ControllerMotionData_t Steam_Controller::GetMotionData( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG_TODO();
    ControllerMotionData_t data = {};
    return data;
}


// Attempt to display origins of given action in the controller HUD, for the currently active action set
// Returns false is overlay is disabled / unavailable, or the user is not in Big Picture mode
bool Steam_Controller::ShowDigitalActionOrigins( ControllerHandle_t controllerHandle, ControllerDigitalActionHandle_t digitalActionHandle, float flScale, float flXPosition, float flYPosition )
{
    PRINT_DEBUG_TODO();
    return true;
}

bool Steam_Controller::ShowAnalogActionOrigins( ControllerHandle_t controllerHandle, ControllerAnalogActionHandle_t analogActionHandle, float flScale, float flXPosition, float flYPosition )
{
    PRINT_DEBUG_TODO();
    return true;
}


// Returns a localized string (from Steam's language setting) for the specified origin
const char* Steam_Controller::GetStringForActionOrigin( EControllerActionOrigin eOrigin )
{
    PRINT_DEBUG("%d", (int)eOrigin);
    int family = -1;
    const int key = origin_key(eOrigin, &family);
    if (key < 0) return "";
    return kOriginNames[family][key];
}

const char* Steam_Controller::GetStringForActionOrigin( EInputActionOrigin eOrigin )
{
    PRINT_DEBUG("%d", (int)eOrigin);
    int family = -1;
    const int key = origin_key(eOrigin, &family);
    if (key < 0) return "";
    return kOriginNames[family][key];
}

// Returns a localized string (from Steam's language setting) for the user-facing action name corresponding to the specified handle
const char* Steam_Controller::GetStringForAnalogActionName( InputAnalogActionHandle_t eActionHandle )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return "Button String";
}

// Get a local path to art for on-screen glyph for a particular origin 
const char* Steam_Controller::GetGlyphForActionOrigin( EControllerActionOrigin eOrigin )
{
    PRINT_DEBUG("%i", eOrigin);

    if (steamcontroller_glyphs.empty()) {
        std::string dir = settings->glyphs_directory;
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_A] = dir + "button_a.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_B] = dir + "button_b.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_X] = dir + "button_x.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_Y] = dir + "button_y.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftBumper] = dir + "shoulder_l.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightBumper] = dir + "shoulder_r.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_Start] = dir + "xbox_button_start.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_Back] = dir + "xbox_button_select.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftTrigger_Pull] = dir + "trigger_l_pull.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftTrigger_Click] = dir + "trigger_l_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightTrigger_Pull] = dir + "trigger_r_pull.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightTrigger_Click] = dir + "trigger_r_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_Move] = dir + "stick_l_move.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_Click] = dir + "stick_l_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadNorth] = dir + "stick_dpad_n.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadSouth] = dir + "stick_dpad_s.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadWest] = dir + "stick_dpad_w.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadEast] = dir + "stick_dpad_e.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_Move] = dir + "stick_r_move.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_Click] = dir + "stick_r_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadNorth] = dir + "stick_dpad_n.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadSouth] = dir + "stick_dpad_s.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadWest] = dir + "stick_dpad_w.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadEast] = dir + "stick_dpad_e.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_North] = dir + "xbox_button_dpad_n.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_South] = dir + "xbox_button_dpad_s.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_West] = dir + "xbox_button_dpad_w.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_East] = dir + "xbox_button_dpad_e.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_Move] = dir + "xbox_button_dpad_move.png";
    }

    // Only Xbox 360 art is known: another controller's origin gets the picture of the same control.
    auto glyph = steamcontroller_glyphs.find(controller_origin(0, origin_key(eOrigin)));
    if (glyph == steamcontroller_glyphs.end()) return "";
    return glyph->second.c_str();
}

const char* Steam_Controller::GetGlyphForActionOrigin( EInputActionOrigin eOrigin )
{
    PRINT_DEBUG("steaminput %i", eOrigin);
    if (steaminput_glyphs.empty()) {
        std::string dir = settings->glyphs_directory;
        steaminput_glyphs[k_EInputActionOrigin_XBox360_A] = dir + "button_a.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_B] = dir + "button_b.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_X] = dir + "button_x.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_Y] = dir + "button_y.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftBumper] = dir + "shoulder_l.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightBumper] = dir + "shoulder_r.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_Start] = dir + "xbox_button_start.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_Back] = dir + "xbox_button_select.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftTrigger_Pull] = dir + "trigger_l_pull.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftTrigger_Click] = dir + "trigger_l_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightTrigger_Pull] = dir + "trigger_r_pull.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightTrigger_Click] = dir + "trigger_r_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_Move] = dir + "stick_l_move.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_Click] = dir + "stick_l_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadNorth] = dir + "stick_dpad_n.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadSouth] = dir + "stick_dpad_s.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadWest] = dir + "stick_dpad_w.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadEast] = dir + "stick_dpad_e.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_Move] = dir + "stick_r_move.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_Click] = dir + "stick_r_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadNorth] = dir + "stick_dpad_n.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadSouth] = dir + "stick_dpad_s.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadWest] = dir + "stick_dpad_w.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadEast] = dir + "stick_dpad_e.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_North] = dir + "xbox_button_dpad_n.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_South] = dir + "xbox_button_dpad_s.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_West] = dir + "xbox_button_dpad_w.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_East] = dir + "xbox_button_dpad_e.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_Move] = dir + "xbox_button_dpad_move.png";
        //steaminput_glyphs[] = dir + "";
    }

    // Only Xbox 360 art is known: another controller's origin gets the picture of the same control.
    auto glyph = steaminput_glyphs.find(input_origin(0, origin_key(eOrigin)));
    if (glyph == steaminput_glyphs.end()) return "";
    return glyph->second.c_str();
}

// Get a local path to a PNG file for the provided origin's glyph. 
const char* Steam_Controller::GetGlyphPNGForActionOrigin( EInputActionOrigin eOrigin, ESteamInputGlyphSize eSize, uint32 unFlags )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return GetGlyphForActionOrigin(eOrigin);
}

// Get a local path to a SVG file for the provided origin's glyph. 
const char* Steam_Controller::GetGlyphSVGForActionOrigin( EInputActionOrigin eOrigin, uint32 unFlags )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return "";
}

// Get a local path to an older, Big Picture Mode-style PNG file for a particular origin
const char* Steam_Controller::GetGlyphForActionOrigin_Legacy( EInputActionOrigin eOrigin )
{
    PRINT_DEBUG_ENTRY();
    return GetGlyphForActionOrigin(eOrigin);
}

// Returns the input type for a particular handle
ESteamInputType Steam_Controller::GetInputTypeForHandle( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG("%llu", controllerHandle);
    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return k_ESteamInputType_Unknown;

    return reported_input_type(settings);
}

const char* Steam_Controller::GetStringForXboxOrigin( EXboxOrigin eOrigin )
{
    PRINT_DEBUG("%d", (int)eOrigin);
    // EXboxOrigin lists the controls in kOriginKeys order, without the d-pad as a whole.
    if (eOrigin < 0 || eOrigin >= k_EXboxOrigin_Count || eOrigin >= kOriginKeys) return "";
    return kOriginNames[1][eOrigin];
}

const char* Steam_Controller::GetGlyphForXboxOrigin( EXboxOrigin eOrigin )
{
    PRINT_DEBUG_TODO();
    return "";
}

EControllerActionOrigin Steam_Controller::GetActionOriginFromXboxOrigin_( ControllerHandle_t controllerHandle, EXboxOrigin eOrigin )
{
    PRINT_DEBUG("%llu %d", controllerHandle, (int)eOrigin);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (controllers.find(controllerHandle) == controllers.end()) return k_EControllerActionOrigin_None;
    if (eOrigin < 0 || eOrigin >= k_EXboxOrigin_Count || eOrigin >= kOriginKeys) return k_EControllerActionOrigin_None;
    return controller_origin(origin_family(reported_input_type(settings)), eOrigin);
}

EInputActionOrigin Steam_Controller::GetActionOriginFromXboxOrigin( InputHandle_t inputHandle, EXboxOrigin eOrigin )
{
    PRINT_DEBUG("%llu %d", inputHandle, (int)eOrigin);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (controllers.find(inputHandle) == controllers.end()) return k_EInputActionOrigin_None;
    if (eOrigin < 0 || eOrigin >= k_EXboxOrigin_Count || eOrigin >= kOriginKeys) return k_EInputActionOrigin_None;
    return input_origin(origin_family(reported_input_type(settings)), eOrigin);
}

EControllerActionOrigin Steam_Controller::TranslateActionOrigin( ESteamInputType eDestinationInputType, EControllerActionOrigin eSourceOrigin )
{
    PRINT_DEBUG("destination %d source %d", (int)eDestinationInputType, (int)eSourceOrigin);
    int source_family = -1;
    const int key = origin_key(eSourceOrigin, &source_family);
    // Unknown: the closest controller the caller's SDK knows. A game on this older interface may predate the PS5
    // values, so it gets PS4 ones.
    if (eDestinationInputType == k_ESteamInputType_Unknown) {
        if (source_family < 0) return eSourceOrigin;
        return source_family == 3 ? controller_origin(2, key) : eSourceOrigin;
    }
    const int family = origin_family(eDestinationInputType);
    // A control the table doesn't hold (a touchpad, gyro): none, as the emulator never reports one.
    return controller_origin(family, key);
}

EInputActionOrigin Steam_Controller::TranslateActionOrigin( ESteamInputType eDestinationInputType, EInputActionOrigin eSourceOrigin )
{
    PRINT_DEBUG("destination %d source %d", (int)eDestinationInputType, (int)eSourceOrigin);
    int source_family = -1;
    const int key = origin_key(eSourceOrigin, &source_family);
    // Unknown: the closest controller the caller's SDK knows. Every SteamInput interface this emulator serves knows the
    // origin it was given, so it stays.
    if (eDestinationInputType == k_ESteamInputType_Unknown) return eSourceOrigin;
    const int family = origin_family(eDestinationInputType);
    // A control the table doesn't hold (a touchpad, gyro): none, as the emulator never reports one.
    return input_origin(family, key);
}

bool Steam_Controller::GetControllerBindingRevision( ControllerHandle_t controllerHandle, int *pMajor, int *pMinor )
{
    PRINT_DEBUG_TODO();
    return false;
}

bool Steam_Controller::GetDeviceBindingRevision( InputHandle_t inputHandle, int *pMajor, int *pMinor )
{
    PRINT_DEBUG_TODO();
    return false;
}

uint32 Steam_Controller::GetRemotePlaySessionID( InputHandle_t inputHandle )
{
    PRINT_DEBUG_TODO();
    return 0;
}

// Get a bitmask of the Steam Input Configuration types opted in for the current session. Returns ESteamInputConfigurationEnableType values.?	
// Note: user can override the settings from the Steamworks Partner site so the returned values may not exactly match your default configuration
uint16 Steam_Controller::GetSessionInputConfigurationSettings()
{
    PRINT_DEBUG_TODO();
    return 0;
}

// Set the trigger effect for a DualSense controller
void Steam_Controller::SetDualSenseTriggerEffect( InputHandle_t inputHandle, const ScePadTriggerEffectParam *pParam )
{
    PRINT_DEBUG_TODO();
}

void Steam_Controller::RunCallbacks()
{
    if (!explicitly_call_run_frame) {
        RunFrame();
    }
}
