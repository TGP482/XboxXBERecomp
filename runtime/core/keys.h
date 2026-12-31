// The keyboard and mouse as a controller, for a game that reads none itself: keys on its buttons, triggers and left
// stick, the mouse on its right stick. On with the F10 panel while GameInfo::keyboard is false
#pragma once
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>

namespace input {
struct Pad;
}

namespace app::keys {

// what a key moves, all the way
enum class Part { Button, Analog, StickX, StickY };

struct Action {
    const char* id;        // in the settings file
    const char* label;     // on the F10 panel
    const char* defaults;  // key names, the key and an alternate. Letters and symbols bind by position as the US key
    Part part;
    int value;             // the button's mask, its place in Pad::analog, or the way the stick goes
};

inline constexpr Action kActions[] = {
    {"left_stick_up", "LEFT STICK UP", "W", Part::StickY, 1},
    {"left_stick_down", "LEFT STICK DOWN", "S", Part::StickY, -1},
    {"left_stick_left", "LEFT STICK LEFT", "A", Part::StickX, -1},
    {"left_stick_right", "LEFT STICK RIGHT", "D", Part::StickX, 1},
    {"a", "A", "Space", Part::Analog, 0},
    {"b", "B", "C", Part::Analog, 1},
    {"x", "X", "F", Part::Analog, 2},
    {"y", "Y", "E", Part::Analog, 3},
    {"left_trigger", "LEFT TRIGGER", "RMB", Part::Analog, 6},
    {"right_trigger", "RIGHT TRIGGER", "LMB", Part::Analog, 7},
    {"white", "WHITE", "Q", Part::Analog, 5},
    {"black", "BLACK", "R", Part::Analog, 4},
    {"left_stick_click", "LEFT STICK CLICK", "Shift", Part::Button, 0x40},
    {"right_stick_click", "RIGHT STICK CLICK", "V", Part::Button, 0x80},
    {"start", "START", "Escape", Part::Button, 0x10},
    {"back", "BACK", "Tab", Part::Button, 0x20},
    {"dpad_up", "D-PAD UP", "1", Part::Button, 0x01},
    {"dpad_down", "D-PAD DOWN", "2", Part::Button, 0x02},
    {"dpad_left", "D-PAD LEFT", "3", Part::Button, 0x04},
    {"dpad_right", "D-PAD RIGHT", "4", Part::Button, 0x08},
};
inline constexpr size_t kActionCount = std::size(kActions);

constexpr float kMinSensitivity = 0.1f;
constexpr float kMaxSensitivity = 20.0f;
constexpr int kMaxDeadZone = 50;

struct MouseSettings {
    float horizontal = 5.0f;  // 0.01 degrees a count for each
    float vertical = 5.0f;
    int dead_zone = 24;  // percent of the stick the game ignores, as in the XDK's samples
    bool invert_y = false;
};
MouseSettings& Mouse();

std::string Binding(size_t action, int slot);  // the key as the player's keyboard labels it, empty for none
void Bind(size_t action, int vk, int slot);    // vk 0 clears the slot; a key the other slot has moves
int PressedKey();                              // a bindable key held now, 0 for none
void Reset();

bool On();
bool Message(uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);  // window thread, true takes it
void Hold(bool hold);  // the game gets none while the panel is open, nor those still held after it
void Apply(int port, input::Pad& pad);  // any thread: over what a controller on the port holds

}  // namespace app::keys
