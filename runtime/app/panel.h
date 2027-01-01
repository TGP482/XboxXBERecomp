#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

namespace input {
struct Pad;
}

// The settings panel on F10. A game turns it on with these in its GameInfo: ui = Draw, message = Message, pad = Pad.
// Its own colours and tabs are given in GameInfo::init. The first start window uses the colours too
namespace app::panel {

void Draw(double fps);
bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);  // F10 toggles, Escape closes
void Pad(int port, input::Pad& pad);  // the game gets no buttons while the panel is open

bool IsOpen();
void Toggle();

// the Xbox logo's black, green, lime and teal
struct Colors {
    ImVec4 background{0.0f, 0.0f, 0.0f, 0.94f};
    ImVec4 border{0.27f, 0.46f, 0.38f, 0.90f};
    ImVec4 line{0.27f, 0.46f, 0.38f, 0.45f};
    ImVec4 text{0.0f, 0.83f, 0.0f, 1.0f};
    ImVec4 heading{0.73f, 1.0f, 0.0f, 1.0f};  // section titles and the open tab
    ImVec4 selected{0.12f, 0.25f, 0.18f, 1.0f};
    ImVec4 tab{0.04f, 0.09f, 0.07f, 1.0f};
    ImVec4 tab_hovered{0.12f, 0.25f, 0.18f, 1.0f};
    ImVec4 button{0.06f, 0.14f, 0.10f, 1.0f};
    ImVec4 button_hovered{0.17f, 0.35f, 0.26f, 1.0f};
    ImVec4 selected_text{};  // on the selected colour, left out it's text and the open tab's is heading
};
void SetColors(const Colors& colors);
const Colors& GetColors();

// a page beside RECOMP SETTINGS
struct Tab {
    const char* title;
    void (*draw)();
    void (*restore)();  // the Defaults button; null leaves out Defaults and Apply
};
void AddTab(const Tab& tab);

// a game's own rows on the settings page, below the heading or row labelled after
struct Rows {
    const char* after;
    void (*draw)();
    void (*restore)();  // on Defaults, may be null
};
void AddRows(const Rows& rows);

// the game's own menu sounds on the panel, which has none itself
enum class Sound {
    Move,    // another row, button or key lights up
    Change,  // an option stepped
    Press,
    Page,    // the panel opened or closed, or shows another page
};
void SetSounds(void (*play)(Sound sound));  // called from the frame; audio::PlayOver is heard while the game loads too
void Play(Sound sound);                     // for a row drawn by hand, the last one in a frame is heard

// A game's own settings page in place of the rows here. The changes it holds wait for Apply, closing the panel drops
// them
struct SettingsPage {
    void (*draw)();
    void (*restore)();  // the Defaults button
    bool (*held)();
    void (*apply)();
    void (*drop)();
};
void SetSettingsPage(const SettingsPage& page);

// the player's language for all the panel's text, rows, tabs and hints included; English without one
void SetTranslation(std::string (*translate)(std::string_view english));
std::string Translate(std::string_view text);

// The settings page for a game's own options menu, on any thread

struct MenuRow {
    std::string section;
    std::string label;
    std::string value;
};
std::vector<MenuRow> SettingsRows();
void StepSettingsRow(const std::string& label, int step);  // -1 or 1. Rows that wait for Apply on F10 apply at once

// What a tab draws with

const ImVec4& TextOn(bool selected);  // the text colour, on the selected colour or not
bool ItemFocused();  // ImGui::IsItemFocused, false while the mouse is used
void Section(const char* title);
int OptionRow(const char* label, const char* value);  // -1 or 1 when stepped, else 0
bool ButtonRow(const char* label);                    // true when picked
void SetHint(const char* text);                       // beside the buttons, for this frame

// for a row drawn by hand: the label on the left, the value and its arrows on the right
struct RowBox {
    float row_w;
    float row_h;
    float value_w;
    float block_w;
    float row_x;
    float row_y;
};
RowBox MeasureRow();
void RowLabel(const RowBox& box, const char* label);
void EndRow(const RowBox& box);  // moves the cursor past the row

int Wrap(int index, int step, int count);
// value clamped to lo to hi, stepped by inc and wrapping around
int StepRange(int value, int lo, int hi, int inc, int step);

}  // namespace app::panel
