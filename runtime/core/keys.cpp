#include "core/keys.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

namespace app::keys {

namespace {

// Key names

struct Name {
    int vk;
    const char* name;
};
// F3, F4 and F10 are the runtime's
constexpr Name kNames[] = {
    {VK_LBUTTON, "LMB"}, {VK_RBUTTON, "RMB"}, {VK_MBUTTON, "MMB"}, {VK_XBUTTON1, "Mouse4"}, {VK_XBUTTON2, "Mouse5"},
    {VK_SPACE, "Space"}, {VK_RETURN, "Enter"}, {VK_ESCAPE, "Escape"}, {VK_BACK, "Backspace"}, {VK_TAB, "Tab"},
    {VK_SHIFT, "Shift"}, {VK_CONTROL, "Ctrl"}, {VK_MENU, "Alt"}, {VK_CAPITAL, "CapsLock"},
    {VK_UP, "Up"}, {VK_DOWN, "Down"}, {VK_LEFT, "Left"}, {VK_RIGHT, "Right"},
    {VK_INSERT, "Insert"}, {VK_DELETE, "Delete"}, {VK_HOME, "Home"}, {VK_END, "End"},
    {VK_PRIOR, "PageUp"}, {VK_NEXT, "PageDown"},
    {'A', "A"}, {'B', "B"}, {'C', "C"}, {'D', "D"}, {'E', "E"}, {'F', "F"}, {'G', "G"}, {'H', "H"}, {'I', "I"},
    {'J', "J"}, {'K', "K"}, {'L', "L"}, {'M', "M"}, {'N', "N"}, {'O', "O"}, {'P', "P"}, {'Q', "Q"}, {'R', "R"},
    {'S', "S"}, {'T', "T"}, {'U', "U"}, {'V', "V"}, {'W', "W"}, {'X', "X"}, {'Y', "Y"}, {'Z', "Z"},
    {'0', "0"}, {'1', "1"}, {'2', "2"}, {'3', "3"}, {'4', "4"}, {'5', "5"}, {'6', "6"}, {'7', "7"}, {'8', "8"},
    {'9', "9"},
    {VK_F1, "F1"}, {VK_F2, "F2"}, {VK_F5, "F5"}, {VK_F6, "F6"}, {VK_F7, "F7"}, {VK_F8, "F8"}, {VK_F9, "F9"},
    {VK_F11, "F11"}, {VK_F12, "F12"},
    {VK_NUMPAD0, "Numpad0"}, {VK_NUMPAD1, "Numpad1"}, {VK_NUMPAD2, "Numpad2"}, {VK_NUMPAD3, "Numpad3"},
    {VK_NUMPAD4, "Numpad4"}, {VK_NUMPAD5, "Numpad5"}, {VK_NUMPAD6, "Numpad6"}, {VK_NUMPAD7, "Numpad7"},
    {VK_NUMPAD8, "Numpad8"}, {VK_NUMPAD9, "Numpad9"}, {VK_ADD, "NumpadPlus"}, {VK_SUBTRACT, "NumpadMinus"},
    {VK_MULTIPLY, "NumpadStar"}, {VK_DIVIDE, "NumpadSlash"}, {VK_DECIMAL, "NumpadPeriod"},
    {VK_OEM_3, "Backtick"}, {VK_OEM_MINUS, "Minus"}, {VK_OEM_PLUS, "Equals"}, {VK_OEM_4, "LBracket"},
    {VK_OEM_6, "RBracket"}, {VK_OEM_5, "Backslash"}, {VK_OEM_1, "Semicolon"}, {VK_OEM_7, "Quote"},
    {VK_OEM_COMMA, "Comma"}, {VK_OEM_PERIOD, "Period"}, {VK_OEM_2, "Slash"},
};

// US layout scan codes of the keys that move with the layout
struct Position {
    int vk;
    UINT scan;
};
constexpr Position kPositions[] = {
    {'1', 0x02}, {'2', 0x03}, {'3', 0x04}, {'4', 0x05}, {'5', 0x06}, {'6', 0x07}, {'7', 0x08}, {'8', 0x09},
    {'9', 0x0A}, {'0', 0x0B}, {VK_OEM_MINUS, 0x0C}, {VK_OEM_PLUS, 0x0D},
    {'Q', 0x10}, {'W', 0x11}, {'E', 0x12}, {'R', 0x13}, {'T', 0x14}, {'Y', 0x15}, {'U', 0x16}, {'I', 0x17},
    {'O', 0x18}, {'P', 0x19}, {VK_OEM_4, 0x1A}, {VK_OEM_6, 0x1B},
    {'A', 0x1E}, {'S', 0x1F}, {'D', 0x20}, {'F', 0x21}, {'G', 0x22}, {'H', 0x23}, {'J', 0x24}, {'K', 0x25},
    {'L', 0x26}, {VK_OEM_1, 0x27}, {VK_OEM_7, 0x28}, {VK_OEM_3, 0x29}, {VK_OEM_5, 0x2B},
    {'Z', 0x2C}, {'X', 0x2D}, {'C', 0x2E}, {'V', 0x2F}, {'B', 0x30}, {'N', 0x31}, {'M', 0x32},
    {VK_OEM_COMMA, 0x33}, {VK_OEM_PERIOD, 0x34}, {VK_OEM_2, 0x35},
};

int Vk(const std::string& name) {
    for (const Name& n : kNames)
        if (_stricmp(n.name, name.c_str()) == 0) return n.vk;
    return 0;
}

const char* NameOf(int vk) {
    for (const Name& n : kNames)
        if (n.vk == vk) return n.name;
    return "";
}

// Binds

struct Keys {
    int slot[2] = {};
};
using Binds = std::array<Keys, kActionCount>;

Keys Parse(const std::string& list) {
    size_t comma = list.find(',');
    Keys keys;
    keys.slot[0] = Vk(list.substr(0, comma));
    if (comma != std::string::npos) keys.slot[1] = Vk(list.substr(comma + 1));
    return keys;
}

std::string Join(const Keys& keys) {
    std::string list = NameOf(keys.slot[0]);
    return keys.slot[1] ? list + "," + NameOf(keys.slot[1]) : list;
}

Binds Defaults() {
    Binds binds;
    for (size_t i = 0; i < kActionCount; i++) binds[i] = Parse(kActions[i].defaults);
    return binds;
}

HWND g_hwnd = nullptr;
std::mutex g_lock;  // the binds, g_ignored and the look
Binds g_binds = Defaults();

// the layout the player types with, which Windows keeps per window thread
HKL Layout() { return GetKeyboardLayout(GetWindowThreadProcessId(g_hwnd, nullptr)); }

// the key the player's layout has at the bind's position
int LiveVk(int vk) {
    for (const Position& p : kPositions) {
        if (p.vk != vk) continue;
        UINT live = MapVirtualKeyExW(p.scan, MAPVK_VSC_TO_VK_EX, Layout());
        return live ? int(live) : vk;
    }
    return vk;
}

std::string Label(int vk) {
    int live = LiveVk(vk);
    if (live == vk) return NameOf(vk);
    UINT c = MapVirtualKeyExW(UINT(live), MAPVK_VK_TO_CHAR, Layout()) & 0x7FFF;  // the top bit flags a dead key
    return c > ' ' && c < 0x7F ? std::string(1, char(c)) : NameOf(vk);
}

bool Down(int vk) { return vk && GetAsyncKeyState(LiveVk(vk)) < 0; }

// Held keys

std::bitset<256> g_ignored;  // down since before the game had the keys, until released
std::atomic<bool> g_hold{false};

bool Playing() {
    return On() && !g_hold && KeyboardPort() >= 0 && g_hwnd && GetForegroundWindow() == g_hwnd;
}

bool Held(int vk) {
    bool down = Down(vk);
    if (!down) g_ignored[size_t(vk)] = false;
    return down && !g_ignored[size_t(vk)];
}

// Mouse

using Clock = std::chrono::steady_clock;

constexpr float kDegreesPerCount = 0.01f;  // at sensitivity 1
constexpr float kTurnSpeed = 200.0f;       // degrees a second at full stick, a guess as each game has its own
constexpr float kStickMax = 32767.0f;
// a game may read the controller several times a frame, all of those get the same stick
constexpr float kLookSeconds = 0.004f;

std::atomic<int> g_dx{0};
std::atomic<int> g_dy{0};
Clock::time_point g_look_read;
float g_look_x = 0;  // the stick, -1 to 1
float g_look_y = 0;

void Clip() {
    RECT r;
    RECT cur;
    GetClientRect(g_hwnd, &r);
    MapWindowPoints(g_hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
    if (!GetClipCursor(&cur) || !EqualRect(&r, &cur)) ClipCursor(&r);
}

void OnRawInput(HRAWINPUT handle) {
    RAWINPUT ri;
    UINT size = sizeof(ri);
    if (GetRawInputData(handle, RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) return;
    if (ri.header.dwType != RIM_TYPEMOUSE) return;
    if (!Playing()) {
        ClipCursor(nullptr);
        return;
    }
    Clip();
    const RAWMOUSE& m = ri.data.mouse;
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) return;  // tablets and remote desktop send positions
    g_dx += m.lLastX;
    g_dy += m.lLastY;
}

// A stick is a turning speed: the counts since the last read over the time they took, so what the game turns in its
// next frame is as far as the mouse went. It starts past the part of the stick the game ignores
void ReadLook() {
    Clock::time_point now = Clock::now();
    float seconds = std::chrono::duration<float>(now - g_look_read).count();
    if (seconds < kLookSeconds) return;
    g_look_read = now;
    const MouseSettings& m = Mouse();
    float per_count = kDegreesPerCount / (kTurnSpeed * seconds);
    float x = float(g_dx.exchange(0)) * m.horizontal * per_count;
    float y = float(-g_dy.exchange(0)) * m.vertical * per_count;
    if (m.invert_y) y = -y;
    float length = std::sqrt(x * x + y * y);
    float scale = 0;
    if (length > 0) {
        float dead = float(m.dead_zone) / 100.0f;
        scale = (dead + std::min(length, 1.0f) * (1.0f - dead)) / length;
    }
    g_look_x = x * scale;
    g_look_y = y * scale;
}

// 4.9 in the settings file, not 4.900000095
double Tenths(float value) { return std::round(value * 10.0) / 10.0; }

// what was held or moved so far is not for the game
void StartOver() {
    std::lock_guard lock(g_lock);
    for (const Name& n : kNames) g_ignored[size_t(n.vk)] = Down(n.vk);
    g_dx = 0;
    g_dy = 0;
    g_look_x = 0;
    g_look_y = 0;
    g_look_read = Clock::now();
}

}  // namespace

MouseSettings& Mouse() {
    static MouseSettings settings;
    return settings;
}

std::string Binding(size_t action, int slot) {
    std::lock_guard lock(g_lock);
    int vk = g_binds[action].slot[slot];
    return vk ? Label(vk) : "";
}

void Bind(size_t action, int vk, int slot) {
    {
        std::lock_guard lock(g_lock);
        Keys& keys = g_binds[action];
        if (vk && keys.slot[1 - slot] == vk) keys.slot[1 - slot] = 0;
        keys.slot[slot] = vk;
    }
    Save();
}

int PressedKey() {
    for (const Name& n : kNames)
        if (Down(n.vk)) return n.vk;
    return 0;
}

void Reset() {
    Mouse() = MouseSettings{};
    std::lock_guard lock(g_lock);
    g_binds = Defaults();
}

bool On() { return kGame.keyboard && !*kGame.keyboard; }

namespace {

void LoadKeys(const void* table) {
    if (!On()) return;
    const toml::table& t = *static_cast<const toml::table*>(table);
    MouseSettings& m = Mouse();
    m.horizontal = std::clamp(t["mouse_sensitivity"].value_or(m.horizontal), kMinSensitivity, kMaxSensitivity);
    m.vertical = std::clamp(t["mouse_vertical_sensitivity"].value_or(m.vertical), kMinSensitivity, kMaxSensitivity);
    m.dead_zone = std::clamp(t["mouse_dead_zone"].value_or(m.dead_zone), 0, kMaxDeadZone);
    m.invert_y = t["invert_mouse"].value_or(m.invert_y);
    const toml::table* keys = t["keys"].as_table();
    if (!keys) return;
    std::lock_guard lock(g_lock);
    for (size_t i = 0; i < kActionCount; i++)
        if (auto v = (*keys)[kActions[i].id].value<std::string>()) g_binds[i] = Parse(*v);
}

void SaveKeys(void* table) {
    if (!On()) return;
    toml::table& t = *static_cast<toml::table*>(table);
    const MouseSettings& m = Mouse();
    t.insert("mouse_sensitivity", Tenths(m.horizontal));
    t.insert("mouse_vertical_sensitivity", Tenths(m.vertical));
    t.insert("mouse_dead_zone", m.dead_zone);
    t.insert("invert_mouse", m.invert_y);
    toml::table keys;
    std::lock_guard lock(g_lock);
    for (size_t i = 0; i < kActionCount; i++) keys.insert(kActions[i].id, Join(g_binds[i]));
    t.insert("keys", keys);
}

void StartMouse() {
    g_hwnd = static_cast<HWND>(Window());
    if (!g_hwnd) return;
    RAWINPUTDEVICE mouse{1, 2, 0, g_hwnd};  // generic desktop page, mouse usage
    if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse))) LOGE("input: raw mouse failed, error %lu", GetLastError());
}

// settings.cpp calls them, only a game with the F10 panel links this file
const bool g_hooked = (g_load_keys = LoadKeys, g_save_keys = SaveKeys, true);

}  // namespace

bool Message(uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    if (!On()) return false;
    if (!g_hwnd) StartMouse();
    switch (msg) {
        case WM_INPUT:
            OnRawInput(reinterpret_cast<HRAWINPUT>(lp));
            return false;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) ClipCursor(nullptr);
            else StartOver();
            return false;
        case WM_SETCURSOR:
            if (LOWORD(lp) != HTCLIENT || !Playing()) return false;
            SetCursor(nullptr);
            *result = TRUE;
            return true;
        case WM_SYSCOMMAND:
            // a bound Alt must not open the window menu
            if ((wp & 0xFFF0) != SC_KEYMENU || !Playing()) return false;
            *result = 0;
            return true;
    }
    return false;
}

void Hold(bool hold) {
    if (!On()) return;
    StartOver();
    g_hold = hold;
}

void Apply(int port, input::Pad& pad) {
    if (port != KeyboardPort() || !Playing()) return;
    std::lock_guard lock(g_lock);
    int x = 0;
    int y = 0;
    for (size_t i = 0; i < kActionCount; i++) {
        bool key = Held(g_binds[i].slot[0]);
        bool alternate = Held(g_binds[i].slot[1]);
        if (!key && !alternate) continue;
        const Action& a = kActions[i];
        switch (a.part) {
            case Part::Button: pad.buttons |= uint16_t(a.value); break;
            case Part::Analog: pad.analog[a.value] = 255; break;
            case Part::StickX: x += a.value; break;
            case Part::StickY: y += a.value; break;
        }
    }
    if (x || y) {
        float reach = x && y ? kStickMax * 0.70710678f : kStickMax;  // the pad's stick has a round gate
        pad.lx = int16_t(float(x) * reach);
        pad.ly = int16_t(float(y) * reach);
    }
    ReadLook();
    if (g_look_x != 0 || g_look_y != 0) {
        pad.rx = int16_t(g_look_x * kStickMax);
        pad.ry = int16_t(g_look_y * kStickMax);
    }
}

}  // namespace app::keys
