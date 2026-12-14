#pragma once

// Hotkeys are stored as Windows virtual-key codes and RegisterHotKey modifier bits on every
// platform (see core/Hotkey.h); Linux translates them to XKB key names when binding.
#ifdef _WIN32
#include <windows.h>
#else
#include <cstdint>

inline constexpr uint32_t MOD_ALT = 0x0001;
inline constexpr uint32_t MOD_CONTROL = 0x0002;
inline constexpr uint32_t MOD_SHIFT = 0x0004;
inline constexpr uint32_t MOD_WIN = 0x0008;

inline constexpr uint32_t VK_BACK = 0x08;
inline constexpr uint32_t VK_TAB = 0x09;
inline constexpr uint32_t VK_RETURN = 0x0D;
inline constexpr uint32_t VK_PAUSE = 0x13;
inline constexpr uint32_t VK_SPACE = 0x20;
inline constexpr uint32_t VK_PRIOR = 0x21;
inline constexpr uint32_t VK_NEXT = 0x22;
inline constexpr uint32_t VK_END = 0x23;
inline constexpr uint32_t VK_HOME = 0x24;
inline constexpr uint32_t VK_LEFT = 0x25;
inline constexpr uint32_t VK_UP = 0x26;
inline constexpr uint32_t VK_RIGHT = 0x27;
inline constexpr uint32_t VK_DOWN = 0x28;
inline constexpr uint32_t VK_SNAPSHOT = 0x2C;
inline constexpr uint32_t VK_INSERT = 0x2D;
inline constexpr uint32_t VK_DELETE = 0x2E;
inline constexpr uint32_t VK_NUMPAD0 = 0x60;
inline constexpr uint32_t VK_NUMPAD1 = 0x61;
inline constexpr uint32_t VK_NUMPAD2 = 0x62;
inline constexpr uint32_t VK_NUMPAD3 = 0x63;
inline constexpr uint32_t VK_NUMPAD4 = 0x64;
inline constexpr uint32_t VK_NUMPAD5 = 0x65;
inline constexpr uint32_t VK_NUMPAD6 = 0x66;
inline constexpr uint32_t VK_NUMPAD7 = 0x67;
inline constexpr uint32_t VK_NUMPAD8 = 0x68;
inline constexpr uint32_t VK_NUMPAD9 = 0x69;
inline constexpr uint32_t VK_MULTIPLY = 0x6A;
inline constexpr uint32_t VK_ADD = 0x6B;
inline constexpr uint32_t VK_SUBTRACT = 0x6D;
inline constexpr uint32_t VK_DECIMAL = 0x6E;
inline constexpr uint32_t VK_DIVIDE = 0x6F;
inline constexpr uint32_t VK_F1 = 0x70;
inline constexpr uint32_t VK_F10 = 0x79;
inline constexpr uint32_t VK_F13 = 0x7C;
inline constexpr uint32_t VK_F24 = 0x87;
inline constexpr uint32_t VK_SCROLL = 0x91;
inline constexpr uint32_t VK_OEM_1 = 0xBA;      // ;
inline constexpr uint32_t VK_OEM_PLUS = 0xBB;   // =
inline constexpr uint32_t VK_OEM_COMMA = 0xBC;  // ,
inline constexpr uint32_t VK_OEM_MINUS = 0xBD;  // -
inline constexpr uint32_t VK_OEM_PERIOD = 0xBE; // .
inline constexpr uint32_t VK_OEM_2 = 0xBF;      // /
inline constexpr uint32_t VK_OEM_3 = 0xC0;      // `
inline constexpr uint32_t VK_OEM_4 = 0xDB;      // [
inline constexpr uint32_t VK_OEM_5 = 0xDC;      // backslash
inline constexpr uint32_t VK_OEM_6 = 0xDD;      // ]
inline constexpr uint32_t VK_OEM_7 = 0xDE;      // '
#endif
