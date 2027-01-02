#pragma once
#include <cstdint>

namespace input {

// the console controller's report, analog buttons are 0-255
struct Pad {
    bool connected = false;
    uint16_t buttons = 0;  // dpad up/down/left/right, start, back, left thumb, right thumb
    uint8_t analog[8] = {};  // A B X Y black white left trigger right trigger
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};

void Init();  // window thread, before boot; the game code window starts it earlier
bool AnyController();  // one is connected
bool PadConnected(int slot);  // controller slot 0-3
// as XINPUT_GAMEPAD masks, the left stick's up and down as the dpad's; triggers and GameInfo::pad left out
uint16_t HeldOnAnyController();
bool PlayStationUsed();  // the last one held there has cross, circle, square and triangle
// the controller the settings put on that port, then GameInfo::pad
Pad Poll(int port);
uint16_t PolledButtons();  // for GameInfo::pad: Pad::buttons as the controller had them, before the game's keys
void Rumble(int port, uint16_t left, uint16_t right);

}  // namespace input
