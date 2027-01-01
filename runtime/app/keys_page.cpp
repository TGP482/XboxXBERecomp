// the MOUSE AND KEYBOARD page on the F10 panel, for the runtime's own keys (core/keys.h)
#include "app/keys_page.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "app/app.h"
#include "app/panel.h"
#include "core/keys.h"

namespace app::panel {

namespace {

// 0.1 to 20.0 in steps of 0.1
void SensitivityRow(const char* label, float& value) {
    char text[16];
    std::snprintf(text, sizeof(text), "%.1f", value);
    int step = OptionRow(label, text);
    if (!step) return;
    value = float(StepRange(int(std::lround(value * 10.0f)), 1, 200, 1, step)) / 10.0f;
    Save();
}

void DrawMouse() {
    keys::MouseSettings& m = keys::Mouse();
    Section("MOUSE");
    SensitivityRow("HORIZONTAL SENSITIVITY", m.horizontal);
    SensitivityRow("VERTICAL SENSITIVITY", m.vertical);
    if (int step = OptionRow("STICK DEAD ZONE", (std::to_string(m.dead_zone) + "%").c_str())) {
        m.dead_zone = StepRange(m.dead_zone, 0, keys::kMaxDeadZone, 1, step);
        Save();
    }
    if (OptionRow("INVERT Y-AXIS", m.invert_y ? "ON" : "OFF")) {
        m.invert_y = !m.invert_y;
        Save();
    }
}

// Key binds

std::atomic<int> g_capture{-1};  // the action waiting for its key, -1 none
int g_capture_slot = 0;          // its box: 0 the key, 1 the alternate
bool g_capture_armed = false;    // everything was let go since the box was picked
int g_capture_done = 0;          // frame of the last bind, the key that bound must not start another
bool g_key_boxed = false;        // a box with a key in it is under the mouse or focused, this frame

void StartCapture(size_t action, int slot) {
    g_capture_slot = slot;
    g_capture_armed = false;
    g_capture = int(action);
}

void PollCapture() {
    if (g_capture < 0) return;
    int vk = keys::PressedKey();
    if (!g_capture_armed) {
        g_capture_armed = !vk;
        return;
    }
    if (!vk) return;
    if (vk != VK_ESCAPE) keys::Bind(size_t(g_capture.load()), vk, g_capture_slot);
    g_capture = -1;
    g_capture_done = ImGui::GetFrameCount();
}

bool CaptureIdle() { return g_capture < 0 && ImGui::GetFrameCount() > g_capture_done + 1; }

std::string KeyText(size_t action, int slot) {
    std::string key = keys::Binding(action, slot);
    if (key.empty()) return slot == 0 ? Translate("UNBOUND") : "";
    for (char& c : key) c = char(std::toupper(uint8_t(c)));
    return key;
}

constexpr float kKeyBoxEms = 10.0f;  // a key box's width, the key and its alternate side by side

// a click or Enter starts the box's capture, a right click or Delete clears it
void KeyBox(size_t action, int slot, const RowBox& box, float x) {
    float w = ImGui::GetFontSize() * kKeyBoxEms;
    bool capturing = g_capture == int(action) && g_capture_slot == slot;
    std::string key = capturing ? Translate("PRESS A KEY") : KeyText(action, slot);
    ImGui::PushID(slot);
    ImGui::SetCursorPos(ImVec2(x, box.row_y));
    bool picked = ImGui::InvisibleButton("##key", ImVec2(w, box.row_h));
    bool focused = ItemFocused();
    bool hovered = ImGui::IsItemHovered();
    bool cleared = ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
                   ((focused || hovered) && ImGui::IsKeyPressed(ImGuiKey_Delete, false));
    bool lit = capturing || focused || hovered;
    ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                              ImGui::GetColorU32(lit ? ImGuiCol_Header : ImGuiCol_FrameBg));
    const char* text = key.c_str();
    float pad = (w - ImGui::CalcTextSize(text).x) * 0.5f;
    ImGui::SetCursorPos(ImVec2(x + std::max(pad, 0.0f), box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(TextOn(lit), "%s", text);
    ImGui::PopID();
    if ((focused || hovered) && !keys::Binding(action, slot).empty()) g_key_boxed = true;
    if (!CaptureIdle()) return;
    if (picked || cleared) Play(Sound::Press);
    if (picked) StartCapture(action, slot);
    if (cleared) keys::Bind(action, 0, slot);
}

// label left, the key and its alternate right, ending where the other rows' values do
void BindRow(size_t action) {
    float gap = ImGui::GetStyle().ItemSpacing.x;
    float w = ImGui::GetFontSize() * kKeyBoxEms;
    RowBox box = MeasureRow();
    float end = box.row_x + box.row_w - box.row_h - gap;
    ImGui::PushID(keys::kActions[action].id);
    RowLabel(box, keys::kActions[action].label);
    KeyBox(action, 0, box, end - w * 2 - gap);
    KeyBox(action, 1, box, end - w);
    ImGui::PopID();
    EndRow(box);
}

// the tab was left or the panel closed since it was last drawn
bool Reopened() {
    static int last = 0;
    int frame = ImGui::GetFrameCount();
    bool gap = frame > last + 1;
    last = frame;
    return gap;
}

const char* Hint() {
    if (g_capture >= 0) return "Press a key or button, Escape cancels";
    return g_key_boxed ? "Right click or Delete clears the key" : "";
}

}  // namespace

void DrawKeysPage() {
    if (Reopened()) g_capture = -1;
    PollCapture();
    DrawMouse();
    g_key_boxed = false;
    Section("KEYBOARD");
    for (size_t i = 0; i < keys::kActionCount; i++) BindRow(i);
    SetHint(Hint());
}

void RestoreKeysPage() {
    g_capture = -1;
    keys::Reset();
    Save();
}

bool BindingKey() { return g_capture >= 0; }

}  // namespace app::panel
