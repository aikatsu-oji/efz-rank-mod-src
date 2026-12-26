#pragma once

#include <array>
#include <string>

namespace netplay::options::keybinds
{
bool IsKeyboardBindingValue(const std::string& value);
bool IsPadBindingValue(const std::string& value);
bool IsBindableValue(const std::string& value);
// True while the key (DIK_...) or the pad button (BUTTON_n) is held down right now.
bool IsBindingValueDown(const std::string& value);
// DirectInput scan code (KEY.ini / DIK_xxx value) <-> the key name shown to the player.
std::string DisplayNameForDik(int dik);
// Capture a fresh key press as a DirectInput scan code. Keys that the game cannot bind (Esc, F1-F15, Enter, Tab, Shift)
// are reported with *blocked = true (and nothing is stored). Returns true when a key was pressed.
bool TryCaptureDik(std::array<uint8_t, 256>* keyDown, int* outDik, bool* blocked);
int VirtualKeyForBindingValue(const std::string& value);
// The DirectInput scan code of a keyboard binding value (DIK_xxx). 0 = not a keyboard key.
int DikForBindingValue(const std::string& value);
std::string NormalizeBindingValue(const std::string& value);
std::string FormatBindingValue(const std::string& value);
void PrimePadButtonState(std::array<uint32_t, 32>* buttonsDown);
bool TryCaptureKeyboardBinding(
    std::array<uint8_t, 256>* keyDown,
    std::string* outValue,
    std::string* outDisplayValue);
bool TryCapturePadBinding(
    std::array<uint32_t, 32>* buttonsDown,
    std::string* outValue,
    std::string* outDisplayValue);
}
