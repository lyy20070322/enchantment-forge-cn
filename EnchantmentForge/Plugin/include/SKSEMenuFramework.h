#pragma once
// ===========================================================================
// SKSEMenuFramework.h
// Minimal header-only SDK for SKSE Menu Framework integration.
// Uses CommonLibSSE-NG's safe REX::W32 to avoid Windows API macro pollution.
// ===========================================================================

#include <RE/Skyrim.h>
#include <REX/W32/KERNEL32.h>
#include <functional>
#include <string>

namespace SKSEMenuFramework
{
    using RenderCallback = void(__stdcall*)();

    inline auto GetFrameworkModule()
    {
        static auto hMod = REX::W32::GetModuleHandleA("SKSEMenuFramework.dll");
        return hMod;
    }

    inline bool IsInstalled()
    {
        return GetFrameworkModule() != nullptr;
    }

    inline void SetSection(const char* sectionName)
    {
        using Fn = void(__stdcall*)(const char*);
        static auto fn = reinterpret_cast<Fn>(
            REX::W32::GetProcAddress(GetFrameworkModule(), "SetSection"));
        if (fn) fn(sectionName);
    }

    inline void AddSectionItem(const char* itemName, RenderCallback cb)
    {
        using Fn = void(__stdcall*)(const char*, RenderCallback);
        static auto fn = reinterpret_cast<Fn>(
            REX::W32::GetProcAddress(GetFrameworkModule(), "AddSectionItem"));
        if (fn) fn(itemName, cb);
    }

} // namespace SKSEMenuFramework
