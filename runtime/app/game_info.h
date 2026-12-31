#pragma once
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace input {
struct Pad;
}

namespace app {

// what the game repo defines once
struct Option {  // a setting in the settings file, flag or value
    const char* key;
    bool* flag;
    uint32_t* value;
};
// a font the game keeps as a picture and a table of where its letters are
struct PictureFont {
    struct Letter {
        uint16_t code;
        uint16_t left;  // in the picture
        uint16_t top;
        uint16_t right;
        uint16_t bottom;
        int16_t before;  // room to its left
        int16_t advance;
    };
    uint32_t width = 0;
    std::vector<uint8_t> alpha;  // the picture, width bytes a row
    float line = 0;              // a line's height in it
    std::vector<Letter> letters;
};
struct GameInfo {
    const wchar_t* title;        // window and splash
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings;        // settings file beside the exe
    const wchar_t* splash;       // .bmp or .png beside the exe
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xbe file name, executable name
    std::vector<Option> options;
    // the settings file's toml::table, for what options cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad);  // a polled pad before the game gets it
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    // xbe file name, SHA-1: other releases the executable runs, each from its own [xbe] named config
    std::vector<std::pair<const char*, const char*>> releases;
    // the title's thread, once per presented frame: a wider shape it was drawn for, null for the console's
    float (*frame_aspect)();
    // render thread: a 3x3 matrix on the shown frame's linear colour, false for none; null for the colour blind setting
    bool (*frame_colour)(float m[9]);
    uint32_t (*language)();  // the console's language, an XC_LANGUAGE id, null for English
    const wchar_t* hdd;      // hard disk folder beside the exe, null for "hdd"
    std::vector<uint8_t> (*font)();  // at boot: a .ttf from the game's files for the F10 panel, empty for none
    PictureFont (*picture_font)();   // at boot: in place of font where the game keeps a picture, no letters for none
    // locked to the rate the title asks Direct3D for, with no MAX FRAME RATE setting: its speed isn't proven above it
    bool title_frame_rate;
    // true: the game's repo feeds it the keyboard and mouse. false: the runtime does (core/keys.h). Unset: neither, and
    // INPUT DEVICES leaves them out
    std::optional<bool> keyboard;
};
extern const GameInfo kGame;

}  // namespace app
