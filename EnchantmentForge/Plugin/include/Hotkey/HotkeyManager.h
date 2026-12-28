#pragma once
// ===========================================================================
// HotkeyManager.h
// ===========================================================================
#include <cstdint>
#include <string>
#include <string_view>

namespace EF
{
    class HotkeyManager
    {
    public:
        static void LoadConfig();
        static void Register();
        // Reads only the toggle key and its modifier again (Hotkey Central calls this after changing them).
        static void ReloadKeys();
        // Only the wanted modifier is held: none for a plain key, exactly Shift / Ctrl / Alt for a combination.
        static bool ModifierMatches() noexcept;
        static std::string ToggleKeyLabel();  // "F8", "Shift + F8"
        static const char* GetDIKName(std::uint32_t a_dik) noexcept;
    };
} // namespace EF
