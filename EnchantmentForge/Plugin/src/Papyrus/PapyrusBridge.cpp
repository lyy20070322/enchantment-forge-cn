// ===========================================================================
// PapyrusBridge.cpp
// Native C++ game bridge for Enchantment Forge.
// Scans all loaded items & genuine gear enchantments from TESDataHandler,
// filters out non-enchantment/Hearthfire/hidden effects, extracts effect
// descriptions, enforces strict Weapon vs Armor/Jewelry compatibility,
// and forges 5-slot items directly into the player's inventory.
// ===========================================================================

#include "Papyrus/PapyrusBridge.h"
#include "State/ForgeState.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <unordered_set>
#include <algorithm>
#include <random>
#include <string>
#include <string_view>
#include <cctype>
#include <new>
#include <fstream>
#include <cstdlib>
#include <cstring>
#include <mutex>

// windows.h (mmsystem) defines PlaySound as a macro, which hides RE::PlaySound
#ifdef PlaySound
#   undef PlaySound
#endif

// (The ExtraDataList constructor workaround is gone: CommonLibSSE-NG 16 calls the game's own constructor.)

namespace EF::Papyrus
{
    static RE::ExtraDataList* CreateSafeExtraDataList()
    {
        auto* raw = RE::calloc<std::uint8_t>(0x30);
        if (!raw) return nullptr;
        auto* list = reinterpret_cast<RE::ExtraDataList*>(raw);
        if (REL::Module::IsAE() && REL::Module::get().version() >= SKSE::RUNTIME_SSE_1_6_629)
        {
            if (auto* player = RE::PlayerCharacter::GetSingleton())
            {
                *reinterpret_cast<std::uintptr_t*>(list) =
                    *reinterpret_cast<std::uintptr_t*>(&player->extraList);
            }
        }
        return list;
    }

    static bool IsEffectValidForWeapon(const RE::EffectSetting* a_mgef) noexcept
    {
        if (!a_mgef) return false;
        return a_mgef->data.castingType == RE::MagicSystem::CastingType::kFireAndForget &&
               (a_mgef->data.delivery == RE::MagicSystem::Delivery::kTouch ||
                a_mgef->data.delivery == RE::MagicSystem::Delivery::kAimed ||
                a_mgef->data.delivery == RE::MagicSystem::Delivery::kTargetActor);
    }

    static bool IsEffectValidForArmor(const RE::EffectSetting* a_mgef) noexcept
    {
        if (!a_mgef) return false;
        return a_mgef->data.castingType == RE::MagicSystem::CastingType::kConstantEffect &&
               a_mgef->data.delivery == RE::MagicSystem::Delivery::kSelf;
    }

    static bool ContainsWordCI(std::string_view haystack, std::string_view needle) noexcept
    {
        if (needle.empty() || haystack.size() < needle.size()) return false;
        auto it = std::search(
            haystack.begin(), haystack.end(),
            needle.begin(), needle.end(),
            [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            });
        return it != haystack.end();
    }

    // Filters out internal/Hearthfire/shrine/trap/disease/perk effects that are not real gear enchantments
    static bool IsJunkOrNonEnchantmentEffect(const RE::EffectSetting* a_mgef, std::string_view a_name, std::string_view a_file) noexcept
    {
        if (!a_mgef) return true;

        // Exclude effects flagged HideInUI
        if (a_mgef->data.flags.any(RE::EffectSetting::EffectSettingData::Flag::kHideInUI))
            return true;

        // Exclude HearthFires.esm completely (contains only adoption/shrine/baking scripts, no gear enchantments)
        if (ContainsWordCI(a_file, "HearthFires.esm"))
            return true;

        // Require a real in-game description (DNAM) so the player always knows what the effect does
        const char* desc = a_mgef->magicItemDescription.c_str();
        if (!desc || std::strlen(desc) < 5)
            return true;

        // Exclude obvious non-gear effect names
        static constexpr std::string_view kBlockedTerms[] = {
            "Hearthfire", "Adoption", "Shrine", "Blessing of", "Pray",
            "Trap", "Hazard", "Dummy", "Test", "Brawl", "Food", "Drink",
            "Well Rested", "Rested", "Lover's Comfort", "Mother's Love", "Father's Love",
            "Sanguinare", "Ataxia", "Bone Break", "Brain Rot", "Rattles", "Rockjoint", "Witbane",
            "Werewolf", "Vampire Lord", "Disguise", "CloakDmg", "debug", " Tracker"
        };
        for (auto term : kBlockedTerms)
        {
            if (ContainsWordCI(a_name, term))
                return true;
        }

        return false;
    }

    struct TraditionalEffectDef
    {
        const char*    label;
        const char*    editorID;
        uint32_t       formID;
        EffectCategory category;
        float          defaultMag;
        int            defaultDur;
        bool           isWeapon;
        const char*    fallbackDesc;
    };

    // Complete catalog of all traditional Skyrim weapon & armor enchantments with descriptions
    static constexpr TraditionalEffectDef kTraditionalEffects[] = {
        // --- Weapon Enchantments ---
        { "火焰伤害",              "EnchFireDamageFFContact",            0x0004605A, EffectCategory::WeaponTrad, 25.f, 0, true,  "点燃的目标受到 <mag> 点火焰伤害。燃烧的目标会承受额外伤害。" },
        { "冰霜伤害",             "EnchFrostDamageFFContact",           0x0004605B, EffectCategory::WeaponTrad, 25.f, 0, true,  "目标受到 <mag> 点冰霜伤害，同时损失生命与耐力。" },
        { "闪电伤害",             "EnchShockDamageFFContact",           0x0004605C, EffectCategory::WeaponTrad, 25.f, 0, true,  "目标受到 <mag> 点闪电伤害，以及其一半的法力伤害。" },
        { "混沌伤害",             "DLC2EnchChaosDamageFFContact",       0x0004605A, EffectCategory::WeaponTrad, 30.f, 0, true,  "火焰、冰霜、闪电各有 50% 几率造成 <mag> 点伤害。" },
        { "炽热灵魂陷阱",          "EnchFierySoulTrapFFContact",         0x0004605A, EffectCategory::WeaponTrad, 15.f, 5, true,  "若目标在 <dur> 秒内死亡，则填充一块灵魂石。同时造成 <mag> 点火焰伤害。" },
        { "吸取生命",            "EnchAbsorbHealthFFContact",          0x000AA155, EffectCategory::WeaponTrad, 20.f, 0, true,  "命中时吸取目标 <mag> 点生命。" },
        { "吸取法力",           "EnchAbsorbMagickaFFContact",         0x000AA156, EffectCategory::WeaponTrad, 25.f, 0, true,  "命中时吸取目标 <mag> 点法力。" },
        { "吸取耐力",           "EnchAbsorbStaminaFFContact",         0x000AA157, EffectCategory::WeaponTrad, 25.f, 0, true,  "命中时吸取目标 <mag> 点耐力。" },
        { "法力伤害",           "EnchMagickaDamageFFContact",         0x0005B44F, EffectCategory::WeaponTrad, 30.f, 0, true,  "目标受到 <mag> 点法力伤害。" },
        { "耐力伤害",           "EnchStaminaDamageFFContact",         0x0005B450, EffectCategory::WeaponTrad, 30.f, 0, true,  "目标受到 <mag> 点耐力伤害。" },
        { "灵魂陷阱",                "EnchSoulTrapFFContact",              0x0005B452, EffectCategory::WeaponTrad,  1.f, 5, true,  "若目标在 <dur> 秒内死亡，则填充一块灵魂石。" },
        { "麻痹",                "EnchParalysisFFContact",             0x000ACBB6, EffectCategory::WeaponTrad,  1.f, 3, true,  "有几率使目标麻痹 <dur> 秒。" },
        { "放逐魔族",            "EnchBanishFFContact",                0x000ACBB5, EffectCategory::WeaponTrad, 25.f, 0, true,  "将等级不超过 <mag> 的召唤魔族放逐回湮灭。" },
        { "驱散亡灵",              "EnchTurnUndeadFFContact",            0x0005B46B, EffectCategory::WeaponTrad, 25.f, 5, true,  "等级不超过 <mag> 的亡灵逃跑 <dur> 秒。" },
        { "恐惧（逃跑）",              "EnchInfluenceConfDownFFContactHigh", 0x000BEE94, EffectCategory::WeaponTrad, 25.f, 10, true, "等级不超过 <mag> 的生物和人类逃离战斗 <dur> 秒。" },
        { "静月月焰灼烧",  "dunSilentMoonsEnchFFContact",        0x0003B0B1, EffectCategory::WeaponTrad, 20.f, 0, true,  "月亮升起时，灼烧目标造成 <mag> 点伤害。" },

        // --- Armor Core Stats & Regen ---
        { "强化生命",           "EnchFortifyHealthConstantSelf",      0x000493AA, EffectCategory::ArmorStats, 50.f, 0, false, "使你的生命提高 <mag> 点。" },
        { "强化法力",          "EnchFortifyMagickaConstantSelf",     0x00049504, EffectCategory::ArmorStats, 50.f, 0, false, "使你的法力提高 <mag> 点。" },
        { "强化耐力",          "EnchFortifyStaminaConstantSelf",     0x00049507, EffectCategory::ArmorStats, 50.f, 0, false, "使你的耐力提高 <mag> 点。" },
        { "强化生命恢复",     "EnchFortifyHealRateConstantSelf",    0x0007A0F8, EffectCategory::ArmorStats, 50.f, 0, false, "生命恢复速度提高 <mag>%。" },
        { "强化法力恢复",    "EnchFortifyMagickaRateConstantSelf", 0x0007A0FD, EffectCategory::ArmorStats, 50.f, 0, false, "法力恢复速度提高 <mag>%。" },
        { "强化耐力恢复",    "EnchFortifyStaminaRateConstantSelf", 0x0007A105, EffectCategory::ArmorStats, 50.f, 0, false, "耐力恢复速度提高 <mag>%。" },
        { "强化负重",     "EnchFortifyCarryConstantSelf",       0x0007A0F4, EffectCategory::ArmorStats, 50.f, 0, false, "负重上限提高 <mag> 点。" },
        { "强化徒手伤害",   "AbFortifyUnarmedDamage",             0x000424E2, EffectCategory::ArmorStats, 25.f, 0, false, "徒手攻击造成 <mag> 点额外伤害。" },
        { "强化护甲值",     "EnchFortifyArmorRatingSelf",         0x00017120, EffectCategory::ArmorStats, 50.f, 0, false, "护甲值提高 <mag> 点。" },

        // --- Armor Skills (Combat, Magic, Stealth, Crafting) ---
        { "强化单手",       "EnchFortifyOneHandedConstantSelf",   0x0007A0FF, EffectCategory::ArmorSkills, 30.f, 0, false, "单手攻击伤害提高 <mag>%。" },
        { "强化双手",       "EnchFortifyTwoHandedConstantSelf",   0x0007A106, EffectCategory::ArmorSkills, 30.f, 0, false, "双手攻击伤害提高 <mag>%。" },
        { "强化箭术（弓）",   "EnchFortifyArcheryConstantSelf",     0x0007A0FE, EffectCategory::ArmorSkills, 30.f, 0, false, "弓与弩的伤害提高 <mag>%。" },
        { "强化格挡",            "EnchFortifyBlockConstantSelf",       0x0007A0F3, EffectCategory::ArmorSkills, 30.f, 0, false, "用盾牌或武器格挡时吸收的伤害提高 <mag>%。" },
        { "强化重甲",      "EnchFortifyHeavy ArmorConstantSelf", 0x0007A0F9, EffectCategory::ArmorSkills, 25.f, 0, false, "重甲技能提高 <mag> 点。" },
        { "强化轻甲",      "EnchFortifyLightArmorConstantSelf",  0x0007A0FB, EffectCategory::ArmorSkills, 25.f, 0, false, "轻甲技能提高 <mag> 点。" },
        { "强化毁灭系",      "EnchFortifyDestructionConstantSelf", 0x0007A0F6, EffectCategory::ArmorSkills, 25.f, 0, false, "毁灭系法术施放消耗降低 <mag>%。" },
        { "强化恢复系",      "EnchFortifyRestorationConstantSelf", 0x0007A101, EffectCategory::ArmorSkills, 25.f, 0, false, "恢复系法术施放消耗降低 <mag>%。" },
        { "强化召唤系",      "EnchFortifyConjurationConstantSelf", 0x0007A0F5, EffectCategory::ArmorSkills, 25.f, 0, false, "召唤系法术施放消耗降低 <mag>%。" },
        { "强化幻术系",         "EnchFortifyIllusionConstantSelf",    0x0007A0FA, EffectCategory::ArmorSkills, 25.f, 0, false, "幻术系法术施放消耗降低 <mag>%。" },
        { "强化变化系",       "EnchFortifyAlterationConstantSelf",  0x0007A0F2, EffectCategory::ArmorSkills, 25.f, 0, false, "变化系法术施放消耗降低 <mag>%。" },
        { "强化锻造",         "EnchFortifySmithingConstantSelf",    0x0007A102, EffectCategory::ArmorSkills, 30.f, 0, false, "武器和护甲的强化效果提高 <mag>%。" },
        { "强化炼金",          "EnchFortifyAlchemyConstantSelf",     0x0008B65C, EffectCategory::ArmorSkills, 30.f, 0, false, "炼制的药水效果提高 <mag>%。" },
        { "强化附魔",       "EnchRobesFortifyEnchantingConstantSelf", 0x00109632, EffectCategory::ArmorSkills, 25.f, 0, false, "新的附魔效果提高 <mag>%。" },
        { "强化潜行",            "EnchFortifySneakConstantSelf",       0x0007A103, EffectCategory::ArmorSkills, 30.f, 0, false, "潜行时更难被发现，效果提高 <mag>%。" },
        { "强化开锁",      "EnchFortifyLockpickingConstantSelf", 0x0007A0FC, EffectCategory::ArmorSkills, 30.f, 0, false, "开锁难度降低 <mag>%。" },
        { "强化偷窃",       "EnchFortifyPickpocketConstantSelf",  0x0007A100, EffectCategory::ArmorSkills, 30.f, 0, false, "偷窃成功率提高 <mag>%。" },
        { "强化交易与口才",  "EnchFortifySpeechcraftConstantSelf", 0x0007A104, EffectCategory::ArmorSkills, 25.f, 0, false, "价格更优惠 <mag>%，说服也更容易。" },

        // --- Armor Resistances & Utility ---
        { "抵抗魔法",             "EnchResistMagicConstantSelf",        0x000B7A35, EffectCategory::ArmorResistUtility, 25.f, 0, false, "魔法抗性提高 <mag>%。" },
        { "抵抗火焰",              "EnchResistFireConstantSelf",         0x00048C8B, EffectCategory::ArmorResistUtility, 35.f, 0, false, "火焰抗性提高 <mag>%。" },
        { "抵抗冰霜",             "EnchResistFrostConstantSelf",        0x00048F45, EffectCategory::ArmorResistUtility, 35.f, 0, false, "冰霜抗性提高 <mag>%。" },
        { "抵抗闪电",             "EnchResistShocktConstantSelf",       0x00049295, EffectCategory::ArmorResistUtility, 35.f, 0, false, "闪电抗性提高 <mag>%。" },
        { "抵抗毒素",            "EnchResistPoisonConstantSelf",       0x000FF15E, EffectCategory::ArmorResistUtility, 50.f, 0, false, "毒素抗性提高 <mag>%。" },
        { "抵抗疾病",           "EnchResistDiseaseConstantSelf",      0x00100E60, EffectCategory::ArmorResistUtility, 50.f, 0, false, "疾病抗性提高 <mag>%。" },
        { "消音（无声移动）", "EnchMuffleConstantSelf",             0x00092A57, EffectCategory::ArmorResistUtility,  1.f, 0, false, "穿戴者脚步消音，无声移动。" },
        { "水下呼吸",           "EnchWaterbreathingConstantSelf",     0x00092A48, EffectCategory::ArmorResistUtility,  1.f, 0, false, "可在水下呼吸而不会溺水。" },
        { "背刺（2倍潜行伤害）",  "DBEnchBackstab",                     0x000FF15C, EffectCategory::ArmorResistUtility,  2.f, 0, false, "单手潜行攻击造成双倍伤害。" },

        // --- Special Abilities ---
        { "龙吼恢复冷却",  "EnchFortifyShoutTimerConstantSelf",  0x0008850D, EffectCategory::SpecialAbility, 25.f, 0, false, "两次龙吼之间的间隔缩短 <mag>%。" },
        { "移动速度提升",     "WispSpeedBuff",                      0x000EFC62, EffectCategory::SpecialAbility, 25.f, 0, false, "移动速度提高 <mag>%。" },
        { "武器攻击速度",      "PerkDualFlurryWeaponSpeed",          0x00108A3E, EffectCategory::SpecialAbility, 20.f, 0, false, "武器挥动速度提高 <mag>%。" },
    };

    static ItemCategory ClassifyWeapon(RE::TESObjectWEAP* a_weap)
    {
        if (a_weap->IsOneHandedSword())  return ItemCategory::Sword;
        if (a_weap->IsOneHandedDagger()) return ItemCategory::Dagger;
        if (a_weap->IsOneHandedAxe())    return ItemCategory::WarAxe;
        if (a_weap->IsOneHandedMace())   return ItemCategory::Mace;
        if (a_weap->IsTwoHandedSword())  return ItemCategory::Greatsword;
        if (a_weap->IsTwoHandedAxe())    return ItemCategory::BattleaxeWarhammer;
        if (a_weap->IsBow())             return ItemCategory::Bow;
        if (a_weap->IsCrossbow())        return ItemCategory::Crossbow;
        if (a_weap->IsStaff())           return ItemCategory::Staff;
        return ItemCategory::Sword;
    }

    static ItemCategory ClassifyArmor(RE::TESObjectARMO* a_armo)
    {
        using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
        if (a_armo->IsShield() || a_armo->HasPartOf(Slot::kShield))
            return ItemCategory::Shield;

        // Slot masks for rings:
        // Slot::kRing is bit 6 (0x40, Right Ring).
        // Common left hand ring mod slots: slot 44 (bit 14), slot 49 (bit 19), slot 56 (bit 26), slot 60 (bit 30).
        constexpr uint32_t kLeftRingMask = (1u << 14) | (1u << 19) | (1u << 26) | (1u << 30);
        const uint32_t slotMask = a_armo->GetSlotMask().underlying();

        if (a_armo->HasPartOf(Slot::kRing) || (slotMask & kLeftRingMask) != 0)
            return ItemCategory::Ring;

        if (a_armo->HasPartOf(Slot::kAmulet))
            return ItemCategory::Amulet;

        const char* name = a_armo->GetName();
        if (name && name[0] != '\0')
        {
            if (CaseInsensitiveContains(name, "ring") || CaseInsensitiveContains(name, "band") || CaseInsensitiveContains(name, "loop"))
                return ItemCategory::Ring;
            if (CaseInsensitiveContains(name, "amulet") || CaseInsensitiveContains(name, "necklace") ||
                CaseInsensitiveContains(name, "locket") || CaseInsensitiveContains(name, "choker") || CaseInsensitiveContains(name, "pendant"))
                return ItemCategory::Amulet;
        }

        if (a_armo->HasPartOf(Slot::kHead) || a_armo->HasPartOf(Slot::kHair) || a_armo->HasPartOf(Slot::kCirclet))
            return ItemCategory::Helmet;
        if (a_armo->HasPartOf(Slot::kHands) || a_armo->HasPartOf(Slot::kForearms))
            return ItemCategory::Gauntlets;
        if (a_armo->HasPartOf(Slot::kFeet) || a_armo->HasPartOf(Slot::kCalves))
            return ItemCategory::Boots;
        if (a_armo->HasPartOf(Slot::kBody))
            return ItemCategory::BodyArmor;

        // Any other wearable armor / cloak / backpack / accessory / jewelry:
        return ItemCategory::AccessoriesAndCloaks;
    }

    // Constant (armor) effects ignore duration; some effects also ignore magnitude (Muffle, Waterbreathing) or area (kNoArea).
    static void ApplyEffectFlags(CatalogEffect& a_ce, const RE::EffectSetting* a_mgef) noexcept
    {
        using Flag = RE::EffectSetting::EffectSettingData::Flag;
        a_ce.noDuration  = !a_ce.isWeapon;
        a_ce.noMagnitude = false;
        a_ce.noArea      = !a_ce.isWeapon;
        if (a_mgef)
        {
            if (a_mgef->data.flags.any(Flag::kNoDuration))  a_ce.noDuration  = true;
            if (a_mgef->data.flags.any(Flag::kNoMagnitude)) a_ce.noMagnitude = true;
            if (a_mgef->data.flags.any(Flag::kNoArea))      a_ce.noArea      = true;
        }
    }

    static void ApplySlotFlags(Slot& a_slot, const RE::EffectSetting* a_mgef) noexcept
    {
        using Flag = RE::EffectSetting::EffectSettingData::Flag;
        a_slot.noDuration  = !a_slot.isWeapon;
        a_slot.noMagnitude = false;
        a_slot.noArea      = !a_slot.isWeapon;
        if (a_mgef)
        {
            if (a_mgef->data.flags.any(Flag::kNoDuration))  a_slot.noDuration  = true;
            if (a_mgef->data.flags.any(Flag::kNoMagnitude)) a_slot.noMagnitude = true;
            if (a_mgef->data.flags.any(Flag::kNoArea))      a_slot.noArea      = true;
        }
    }

    static const CatalogEffect* FindCatalogEffect(const ForgeState& a_state, uint32_t a_formID) noexcept
    {
        for (const auto& ce : a_state.allEffects)
            if (ce.formID == a_formID)
                return &ce;
        return nullptr;
    }

    static void BuildCatalogs()
    {
        auto& state = ForgeState::Get();
        if (state.catalogsBuilt) return;

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) return;

        std::lock_guard lock(state.mutex);
        if (state.catalogsBuilt) return;

        state.allItems.clear();
        state.allEffects.clear();

        // Track EnchantmentItems that are genuinely used on playable Weapons or Armors/Jewelry
        std::unordered_set<RE::EnchantmentItem*> genuineGearEnchants;

        // 1. Scan all playable Weapons
        for (auto* weap : dataHandler->GetFormArray<RE::TESObjectWEAP>())
        {
            if (!weap) continue;
            if (!weap->GetPlayable() || weap->IsBound()) continue;
            if ((weap->formFlags & 4) != 0) continue;

            const char* name = weap->GetName();
            if (!name || name[0] == '\0') continue;

            if (weap->formEnchanting)
            {
                genuineGearEnchants.insert(weap->formEnchanting);
                if (weap->formEnchanting->data.baseEnchantment)
                    genuineGearEnchants.insert(weap->formEnchanting->data.baseEnchantment);
            }

            CatalogItem ci;
            ci.formID   = weap->GetFormID();
            ci.name     = name;
            ci.category = ClassifyWeapon(weap);
            ci.isWeapon = true;
            ci.hasBaseEnchant = weap->formEnchanting != nullptr;
            if (auto* file = weap->GetFile(0))
                ci.pluginName = file->GetFilename();
            state.allItems.push_back(std::move(ci));
        }

        // 2. Scan all playable Armors, Shields, Rings, Amulets, Helmets, Boots, Gauntlets, Cloaks, Backpacks & Accessories
        for (auto* armo : dataHandler->GetFormArray<RE::TESObjectARMO>())
        {
            if (!armo) continue;
            if ((armo->formFlags & RE::TESObjectARMO::RecordFlags::kNonPlayable) != 0) continue;

            const char* name = armo->GetName();
            if (!name || name[0] == '\0') continue;

            ItemCategory cat = ClassifyArmor(armo);

            if (armo->formEnchanting)
            {
                genuineGearEnchants.insert(armo->formEnchanting);
                if (armo->formEnchanting->data.baseEnchantment)
                    genuineGearEnchants.insert(armo->formEnchanting->data.baseEnchantment);
            }

            CatalogItem ci;
            ci.formID   = armo->GetFormID();
            ci.name     = name;
            ci.category = cat;
            ci.isWeapon = false;
            ci.hasBaseEnchant = armo->formEnchanting != nullptr;
            if (auto* file = armo->GetFile(0))
                ci.pluginName = file->GetFilename();
            state.allItems.push_back(std::move(ci));
        }

        std::sort(state.allItems.begin(), state.allItems.end(),
            [](const CatalogItem& a, const CatalogItem& b) {
                return a.name < b.name;
            });

        // 3. Add all curated traditional Skyrim enchantments first
        std::unordered_set<uint32_t> seenEffectFormIDs;
        for (const auto& def : kTraditionalEffects)
        {
            RE::TESForm* foundForm = RE::TESForm::LookupByEditorID(def.editorID);
            if (!foundForm && def.formID != 0)
            {
                foundForm = RE::TESForm::LookupByID(def.formID);
            }
            if (foundForm)
            {
                uint32_t fid = foundForm->GetFormID();
                // Without editor-ID support (e.g. no powerofthree's Tweaks) some entries fall back to a
                // shared form ID (Chaos Damage / Fiery Soul Trap -> Fire Damage). Skip those duplicates;
                // the real effects are still picked up by the load-order scan below.
                if (seenEffectFormIDs.contains(fid))
                    continue;
                std::string desc = def.fallbackDesc;
                if (auto* mgef = foundForm->As<RE::EffectSetting>())
                {
                    const char* gameDesc = mgef->magicItemDescription.c_str();
                    if (gameDesc && std::strlen(gameDesc) >= 5)
                        desc = gameDesc;
                }

                CatalogEffect ce;
                ce.formID      = fid;
                ce.name        = def.label;
                ce.description = std::move(desc);
                ce.sourceInfo  = "原版天际";
                ce.category    = def.category;
                ce.defaultMag  = def.defaultMag;
                ce.defaultDur  = def.defaultDur;
                ce.isWeapon    = def.isWeapon;
                ApplyEffectFlags(ce, foundForm->As<RE::EffectSetting>());
                state.allEffects.push_back(std::move(ce));
                seenEffectFormIDs.insert(fid);
            }
        }

        // 4. Scan genuine gear EnchantmentItem (ENCH) records across Vanilla + DLC + Mods
        for (auto* ench : dataHandler->GetFormArray<RE::EnchantmentItem>())
        {
            if (!ench) continue;

            // Skip food items
            if (ench->data.flags.any(RE::EnchantmentItem::EnchantmentFlag::kFoodItem))
                continue;

            // Only include EnchantmentItems that are actually used on playable Weapons/Armors,
            // or have wornRestrictions / baseEnchantment defined as real gear enchantments!
            bool isGearEnch = genuineGearEnchants.contains(ench) ||
                              (ench->data.wornRestrictions != nullptr) ||
                              (ench->data.baseEnchantment != nullptr);
            if (!isGearEnch)
                continue;

            const char* enchName = ench->GetFullName();

            for (auto* eff : ench->effects)
            {
                if (!eff || !eff->baseEffect) continue;
                auto* mgef = eff->baseEffect;
                uint32_t fid = mgef->GetFormID();
                if (seenEffectFormIDs.contains(fid)) continue;

                const char* mgefName = mgef->GetFullName();
                if (!mgefName || mgefName[0] == '\0' || mgefName[0] == '_')
                    continue;

                std::string fileStr = "游戏内";
                if (auto* file = mgef->GetFile(0))
                {
                    fileStr = file->GetFilename();
                }

                // Filter out Hearthfire, hidden UI effects, script/trap/disease effects, and effects without descriptions
                if (IsJunkOrNonEnchantmentEffect(mgef, mgefName, fileStr))
                    continue;

                bool validWeap  = IsEffectValidForWeapon(mgef);
                bool validArmor = IsEffectValidForArmor(mgef);
                if (!validWeap && !validArmor)
                    continue;

                seenEffectFormIDs.insert(fid);

                std::string displayName = mgefName;
                if (enchName && enchName[0] != '\0' && std::string_view(enchName) != std::string_view(mgefName))
                {
                    displayName = std::string(mgefName) + " (" + enchName + ")";
                }

                float defMag = eff->effectItem.magnitude > 0.f ? eff->effectItem.magnitude : 25.f;
                int defDur   = static_cast<int>(eff->effectItem.duration);

                CatalogEffect ce;
                ce.formID      = fid;
                ce.name        = std::move(displayName);
                ce.description = mgef->magicItemDescription.c_str();
                ce.sourceInfo  = std::move(fileStr);
                ce.category    = EffectCategory::InGameDynamic;
                ce.defaultMag  = defMag;
                ce.defaultDur  = defDur;
                ce.isWeapon    = validWeap;
                ApplyEffectFlags(ce, mgef);
                state.allEffects.push_back(std::move(ce));
            }
        }

        state.catalogsBuilt = true;
        SKSE::log::info("[EF] Built catalogs: {} playable items, {} genuine gear enchantments.",
            state.allItems.size(), state.allEffects.size());
    }

    static bool HasBaseEnchantment(uint32_t a_formID) noexcept
    {
        auto* form = RE::TESForm::LookupByID(a_formID);
        auto* ench = form ? form->As<RE::TESEnchantableForm>() : nullptr;
        return ench && ench->formEnchanting != nullptr;
    }

    static bool RollRandomItemInternal(ForgeState& state, ItemCategory cat)
    {
        std::vector<const CatalogItem*> candidates;
        candidates.reserve(256);

        // Prefer unenchanted base items first so random rolls produce clean base gear
        for (const auto& item : state.allItems)
        {
            if (cat != ItemCategory::All && item.category != cat)
                continue;

            auto* form = RE::TESForm::LookupByID(item.formID);
            if (auto* enchForm = form ? form->As<RE::TESEnchantableForm>() : nullptr)
            {
                if (enchForm->formEnchanting != nullptr)
                    continue;
            }
            candidates.push_back(&item);
        }

        // Fallback to any item in that category if all were pre-enchanted
        if (candidates.empty())
        {
            for (const auto& item : state.allItems)
            {
                if (cat == ItemCategory::All || item.category == cat)
                    candidates.push_back(&item);
            }
        }

        if (candidates.empty())
        {
            state.SetResult("该分类下没有找到物品！", true);
            return false;
        }

        static std::mt19937 rng{ std::random_device{}() };
        std::uniform_int_distribution<std::size_t> dist(0, candidates.size() - 1);
        const CatalogItem* chosen = candidates[dist(rng)];

        int cleared = state.EnforceTargetType(chosen->isWeapon);
        state.targetBaseFormID   = chosen->formID;
        state.targetBaseName     = chosen->name + " (" + chosen->pluginName + ")";
        state.targetFromEquipped = false;
        state.replaceEquipped    = false;
        state.targetHasBaseEnchantment = HasBaseEnchantment(chosen->formID);
        if (cleared > 0)
        {
            state.SetResult("已随机物品：" + chosen->name +
                "（已清除 " + std::to_string(cleared) + " 个不兼容的附魔槽）。");
        }
        else
        {
            state.SetResult("已随机物品：" + chosen->name);
        }
        return true;
    }

    static std::string GetEquippedSlotLabel(RE::TESBoundObject* obj, RE::InventoryEntryData* entry, RE::PlayerCharacter* player)
    {
        if (!obj) return "已装备物品";

        if (obj->IsWeapon())
        {
            if (player && player->GetEquippedObject(false) == obj)
                return "武器（右手）";
            if (player && player->GetEquippedObject(true) == obj)
                return "副手 / 左手武器";
            return "已装备武器";
        }

        if (auto* armor = obj->As<RE::TESObjectARMO>())
        {
            const auto mask = armor->GetSlotMask().underlying();

            // Left Hand Ring slots (commonly 44, 49, 56)
            if (mask & (1 << 14) || mask & (1 << 19) || mask & (1 << 26))
                return "左手戒指";
            // Cloak / Cape (commonly 46)
            if (mask & (1 << 16))
                return "披风 / 斗篷";
            // Backpack / Quiver (commonly 47)
            if (mask & (1 << 17))
                return "背包 / 箭袋";
            // Earrings (commonly 43, 55)
            if (mask & (1 << 13) || mask & (1 << 25))
                return "耳环 / 耳部";
            // Vanilla slots
            if (mask & (1 << 6))
                return "戒指（右手）";
            if (mask & (1 << 5))
                return "护符 / 项链";
            if (mask & (1 << 2))
                return "身体护甲 / 长袍";
            if (mask & (1 << 0) || mask & (1 << 1) || mask & (1 << 12))
                return "头部 / 头环 / 兜帽";
            if (mask & (1 << 3) || mask & (1 << 4))
                return "护手 / 手套";
            if (mask & (1 << 7) || mask & (1 << 8))
                return "靴子 / 鞋子";
            if (mask & (1 << 9))
                return "盾牌";
            if (mask & (1 << 24))
                return "腰带 / 腰部";
            if (mask & (1 << 10))
                return "尾巴";

            return "配饰（模组部位）";
        }

        return "已装备物品";
    }

    static RE::ExtraDataList* FindWornExtraList(RE::PlayerCharacter* a_player, RE::FormID a_formID, RE::TESBoundObject** a_outObj);

    static void RefreshEquippedItemsInternal()
    {
        auto& state = ForgeState::Get();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        std::vector<EquippedItemEntry> list;
        std::unordered_set<uint32_t> addedForms;

        auto addEntry = [&](RE::TESBoundObject* obj, RE::InventoryEntryData* entry) {
            if (!obj) return;
            uint32_t fid = obj->GetFormID();
            if (addedForms.count(fid)) return;
            addedForms.insert(fid);

            EquippedItemEntry e;
            e.formID   = fid;
            e.isWeapon = obj->IsWeapon();

            // Name
            const char* dispName = entry ? entry->GetDisplayName() : nullptr;
            if (dispName && dispName[0] != '\0')
                e.name = dispName;
            else if (obj->GetName() && obj->GetName()[0] != '\0')
                e.name = obj->GetName();
            else
                e.name = "未命名已装备物品";

            // Plugin source
            auto* file = obj->GetFile(0);
            e.pluginName = file ? file->GetFilename() : "游戏内 / 动态";

            // Slot label
            e.slotLabel = GetEquippedSlotLabel(obj, entry, player);

            // Enchantment info
            if (auto* ef = obj->As<RE::TESEnchantableForm>())
                e.hasBaseEnchant = ef->formEnchanting != nullptr;
            if (auto* wornList = FindWornExtraList(player, fid, nullptr))
            {
                e.hasPlayerEnchant = wornList->HasType(RE::ExtraDataType::kEnchantment);
                e.isQuestItem      = wornList->HasQuestObjectAlias();
            }
            if (entry && entry->IsEnchanted())
            {
                e.isEnchanted = true;
                if (auto* ench = entry->GetEnchantment())
                {
                    if (ench->GetName() && ench->GetName()[0] != '\0')
                        e.enchantName = ench->GetName();
                    else
                        e.enchantName = "自定义附魔";
                }
            }
            else if (auto* ench = obj->As<RE::TESEnchantableForm>() ? obj->As<RE::TESEnchantableForm>()->formEnchanting : nullptr)
            {
                e.isEnchanted = true;
                if (ench->GetName() && ench->GetName()[0] != '\0')
                    e.enchantName = ench->GetName();
                else
                    e.enchantName = "基础附魔";
            }

            list.push_back(std::move(e));
        };

        // 1. Scan player's inventory changes for all worn items (catches ALL modded slots: rings, cloaks, earrings, etc.)
        auto* invChanges = player->GetInventoryChanges(false);
        if (invChanges && invChanges->entryList)
        {
            for (auto* entry : *invChanges->entryList)
            {
                if (entry && entry->object && entry->IsWorn())
                {
                    addEntry(entry->object, entry);
                }
            }
        }

        // 2. Scan right and left hand
        if (auto* rh = player->GetEquippedObject(false))
        {
            if (auto* bo = rh->As<RE::TESBoundObject>())
                addEntry(bo, nullptr);
        }
        if (auto* lh = player->GetEquippedObject(true))
        {
            if (auto* bo = lh->As<RE::TESBoundObject>())
                addEntry(bo, nullptr);
        }

        // 3. Fallback scan for standard and common modded worn armor slots
        using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
        static const std::array<Slot, 12> kScanSlots = {
            Slot::kBody,
            static_cast<Slot>(static_cast<uint32_t>(Slot::kHead) | static_cast<uint32_t>(Slot::kCirclet)),
            Slot::kHands,
            Slot::kFeet,
            Slot::kRing,
            Slot::kAmulet,
            Slot::kShield,
            static_cast<Slot>(1 << 14), // Slot 44 (Left Hand Ring / Face)
            static_cast<Slot>(1 << 16), // Slot 46 (Cloaks / Capes)
            static_cast<Slot>(1 << 17), // Slot 47 (Backpacks)
            static_cast<Slot>(1 << 19), // Slot 49 (Left Hand Ring alt)
            static_cast<Slot>(1 << 25)  // Slot 55 (Earrings)
        };
        for (auto s : kScanSlots)
        {
            if (auto* arm = player->GetWornArmor(s))
            {
                addEntry(arm, nullptr);
            }
        }

        // Sort items logically: Weapons first, then by slot label, then by name
        std::sort(list.begin(), list.end(), [](const EquippedItemEntry& a, const EquippedItemEntry& b) {
            if (a.isWeapon != b.isWeapon)
                return a.isWeapon > b.isWeapon;
            if (a.slotLabel != b.slotLabel)
                return a.slotLabel < b.slotLabel;
            return a.name < b.name;
        });

        std::lock_guard lock(state.mutex);
        state.equippedItems = std::move(list);
    }

    static void CaptureBaseItem(int slotCode)
    {
        auto& state  = ForgeState::Get();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        RE::TESBoundObject* item = nullptr;

        if (slotCode == 0) // Right hand
        {
            auto* form = player->GetEquippedObject(false);
            if (form) item = form->As<RE::TESBoundObject>();
        }
        else if (slotCode == 1) // Left hand
        {
            auto* form = player->GetEquippedObject(true);
            if (form) item = form->As<RE::TESBoundObject>();
        }
        else
        {
            using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
            Slot mask  = Slot::kBody;
            if      (slotCode == 3) mask = static_cast<Slot>(static_cast<uint32_t>(Slot::kHead) | static_cast<uint32_t>(Slot::kHair) | static_cast<uint32_t>(Slot::kCirclet));
            else if (slotCode == 4) mask = Slot::kRing;
            else if (slotCode == 5) mask = Slot::kAmulet;
            else if (slotCode == 6) mask = Slot::kHands;
            else if (slotCode == 7) mask = Slot::kFeet;
            else if (slotCode == 8) mask = Slot::kShield;

            item = player->GetWornArmor(mask);
        }

        std::lock_guard lock(state.mutex);
        if (item)
        {
            int cleared = state.EnforceTargetType(item->IsWeapon());
            state.targetBaseFormID   = item->GetFormID();
            state.targetBaseName     = item->GetName();
            state.randomCategoryMode = ItemCategory::All;
            state.rollRandomOnForge  = false;
            state.targetFromEquipped = true;
            state.targetHasBaseEnchantment = HasBaseEnchantment(item->GetFormID());
            if (state.targetBaseName.empty())
                state.targetBaseName = "已选择已装备物品";
            if (cleared > 0)
            {
                state.SetResult("已抓取已装备物品：" + state.targetBaseName +
                    "（已清除 " + std::to_string(cleared) + " 个不兼容的附魔槽）。");
            }
            else
            {
                state.SetResult("已抓取已装备物品：" + state.targetBaseName);
            }
        }
        else
        {
            state.SetResult("该部位没有装备任何物品！", true);
        }
    }

    static RE::ExtraDataList* FindWornExtraList(RE::PlayerCharacter* a_player, RE::FormID a_formID, RE::TESBoundObject** a_outObj);

    // 1.3.0: extracts the enchantment of ANY equipped item (weapon, armour, jewellery,
    // modded slots). 1.2.0 only read the right-hand weapon.
    static void ExtractEnchantmentFromForm(RE::FormID a_formID)
    {
        auto& state  = ForgeState::Get();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        RE::EnchantmentItem* enchant = nullptr;
        RE::TESBoundObject*  obj     = nullptr;
        if (auto* xList = FindWornExtraList(player, a_formID, &obj))
        {
            if (auto* xEnch = xList->GetByType<RE::ExtraEnchantment>())
                enchant = xEnch->enchantment;
        }
        if (!obj)
            obj = RE::TESForm::LookupByID<RE::TESBoundObject>(a_formID);
        if (!enchant && obj)
        {
            if (auto* ef = obj->As<RE::TESEnchantableForm>())
                enchant = ef->formEnchanting;
        }
        const bool isWeapon = obj && obj->IsWeapon();
        const std::string itemName = obj && obj->GetName() ? obj->GetName() : "该物品";

        std::lock_guard lock(state.mutex);
        if (!enchant)
        {
            state.SetResult("在 " + itemName + " 上没有找到附魔。", true);
            return;
        }

        // Slots of the other item type can't be combined with these effects
        state.EnforceTargetType(isWeapon);

        // Fill the selected slot first, then the next free slots (wrapping around),
        // so enchantments from several items can be combined.
        std::vector<int> order;
        const int start = std::clamp(state.selectedSlot, 0, 4);
        order.push_back(start);
        for (int k = 1; k < 5; ++k)
        {
            const int idx = (start + k) % 5;
            if (!state.slots[idx].active)
                order.push_back(idx);
        }

        uint32_t filled = 0;
        uint32_t total  = 0;
        for (uint32_t i = 0; i < enchant->effects.size(); ++i)
        {
            auto* eff = enchant->effects[i];
            if (!eff || !eff->baseEffect) continue;
            ++total;
            if (filled >= order.size()) continue;

            auto& slot        = state.slots[order[filled]];
            slot = Slot{};
            slot.effectFormID = eff->baseEffect->GetFormID();
            slot.label        = eff->baseEffect->GetFullName();
            slot.rawDesc      = eff->baseEffect->magicItemDescription.c_str()
                                ? eff->baseEffect->magicItemDescription.c_str() : "";
            slot.magnitude    = eff->effectItem.magnitude;
            slot.duration     = eff->effectItem.duration;
            slot.area         = eff->effectItem.area;
            slot.isWeapon     = isWeapon;
            slot.active       = true;
            slot.defaultMag   = slot.magnitude > 0.f ? slot.magnitude : 25.f;
            slot.defaultDur   = slot.duration;
            if (const auto* ce = FindCatalogEffect(state, slot.effectFormID))
            {
                slot.defaultMag = ce->defaultMag;
                slot.defaultDur = ce->defaultDur;
            }
            ApplySlotFlags(slot, eff->baseEffect);
            state.ClampSlot(slot);
            ++filled;
        }
        if (filled > 0)
            state.selectedSlot = order[filled - 1];
        std::string msg = "已从 " + itemName + " 提取 " + std::to_string(filled) + " 个" + (isWeapon ? "武器" : "护甲") +
                          "效果，从槽位 " + std::to_string(start + 1) + " 开始。";
        if (total > filled)
            msg += " " + std::to_string(total - filled) + " 个未能放入：请先空出一个槽位。";
        state.SetResult(msg, total > filled && filled == 0);
    }

    static void ExtractEnchantment(int slotCode)
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        // slot 1 = right hand (the button above the slots)
        auto* form = slotCode == 1 ? player->GetEquippedObject(false) : nullptr;
        if (!form)
        {
            auto& state = ForgeState::Get();
            std::lock_guard lock(state.mutex);
            state.SetResult("你的右手没有装备任何物品。", true);
            return;
        }
        ExtractEnchantmentFromForm(form->GetFormID());
    }

    // -----------------------------------------------------------------------
    // Presets: Data/SKSE/Plugins/EnchantmentForge_Presets.ini
    //   [Preset Name]
    //   Type = Weapon | Armor
    //   ItemName = optional custom name
    //   Charge = 3000
    //   Slot1 = Skyrim.esm|0x04605A|25|0|0     (plugin | local form ID | power | duration | area)
    // Effects are stored by plugin + local ID so presets survive load-order changes.
    // -----------------------------------------------------------------------
    static constexpr const char* kPresetPath = "Data/SKSE/Plugins/EnchantmentForge_Presets.ini";

    struct PresetSlot
    {
        std::string plugin;
        uint32_t    localID  = 0;
        float       mag      = 25.f;
        int         dur      = 0;
        int         area     = 0;
    };

    struct Preset
    {
        std::string             name;
        bool                    isWeapon = false;
        std::string             itemName;
        float                   charge   = 3000.f;
        std::vector<PresetSlot> slots;
    };

    static std::vector<Preset> g_presets;
    static bool                g_presetsLoaded = false;

    static std::string TrimCopy(std::string_view a_sv)
    {
        std::size_t b = 0, e = a_sv.size();
        while (b < e && std::isspace(static_cast<unsigned char>(a_sv[b]))) ++b;
        while (e > b && std::isspace(static_cast<unsigned char>(a_sv[e - 1]))) --e;
        return std::string(a_sv.substr(b, e - b));
    }

    static std::vector<std::string> SplitPipe(const std::string& a_s)
    {
        std::vector<std::string> out;
        std::size_t start = 0;
        while (true)
        {
            auto pos = a_s.find('|', start);
            out.push_back(TrimCopy(std::string_view(a_s).substr(start, pos == std::string::npos ? std::string::npos : pos - start)));
            if (pos == std::string::npos) break;
            start = pos + 1;
        }
        return out;
    }

    static void PublishPresetNames()
    {
        auto& state = ForgeState::Get();
        std::vector<std::string> names;
        names.reserve(g_presets.size());
        for (const auto& p : g_presets) names.push_back(p.name);

        std::lock_guard lock(state.mutex);
        state.presetNames = std::move(names);
        if (state.selectedPreset >= static_cast<int>(state.presetNames.size()))
            state.selectedPreset = static_cast<int>(state.presetNames.size()) - 1;
    }

    static void LoadPresetsFile()
    {
        g_presets.clear();
        std::ifstream file(kPresetPath);
        if (file.is_open())
        {
            std::string line;
            Preset* cur = nullptr;
            while (std::getline(file, line))
            {
                std::string t = TrimCopy(line);
                if (t.empty() || t[0] == ';' || t[0] == '#') continue;
                if (t.front() == '[' && t.back() == ']')
                {
                    g_presets.push_back(Preset{});
                    cur = &g_presets.back();
                    cur->name = TrimCopy(std::string_view(t).substr(1, t.size() - 2));
                    continue;
                }
                if (!cur) continue;
                auto eq = t.find('=');
                if (eq == std::string::npos) continue;
                std::string key = TrimCopy(std::string_view(t).substr(0, eq));
                std::string val = TrimCopy(std::string_view(t).substr(eq + 1));

                if (key == "Type")          cur->isWeapon = (val == "Weapon");
                else if (key == "ItemName") cur->itemName = val;
                else if (key == "Charge")   cur->charge   = std::strtof(val.c_str(), nullptr);
                else if (key.rfind("Slot", 0) == 0)
                {
                    auto parts = SplitPipe(val);
                    if (parts.size() < 4) continue;
                    PresetSlot ps;
                    ps.plugin  = parts[0];
                    ps.localID = static_cast<uint32_t>(std::strtoul(parts[1].c_str(), nullptr, 0));
                    ps.mag     = std::strtof(parts[2].c_str(), nullptr);
                    ps.dur     = static_cast<int>(std::strtol(parts[3].c_str(), nullptr, 10));
                    ps.area    = parts.size() > 4 ? static_cast<int>(std::strtol(parts[4].c_str(), nullptr, 10)) : 0;
                    if (cur->slots.size() < 5) cur->slots.push_back(std::move(ps));
                }
            }
            // Drop unnamed / empty sections
            std::erase_if(g_presets, [](const Preset& p) { return p.name.empty(); });
        }
        g_presetsLoaded = true;
        PublishPresetNames();
        SKSE::log::info("[EF] Loaded {} preset(s) from {}", g_presets.size(), kPresetPath);
    }

    static bool SavePresetsFile()
    {
        std::ofstream file(kPresetPath, std::ios::trunc);
        if (!file.is_open())
        {
            SKSE::log::error("[EF] Could not write {}", kPresetPath);
            return false;
        }
        file << "; Enchantment Forge presets. Managed in-game; safe to edit or share.\n";
        file << "; SlotN = Plugin | LocalFormID | Power | Duration | Area\n\n";
        for (const auto& p : g_presets)
        {
            file << '[' << p.name << "]\n";
            file << "Type = " << (p.isWeapon ? "Weapon" : "Armor") << '\n';
            if (!p.itemName.empty()) file << "ItemName = " << p.itemName << '\n';
            file << "Charge = " << static_cast<int>(p.charge) << '\n';
            for (std::size_t i = 0; i < p.slots.size(); ++i)
            {
                const auto& s = p.slots[i];
                char idBuf[16];
                std::snprintf(idBuf, sizeof(idBuf), "0x%06X", s.localID);
                file << "Slot" << (i + 1) << " = " << s.plugin << " | " << idBuf << " | "
                     << static_cast<int>(s.mag) << " | " << s.dur << " | " << s.area << '\n';
            }
            file << '\n';
        }
        return true;
    }

    static std::string SanitizePresetName(std::string a_name)
    {
        for (auto& c : a_name)
            if (c == '[' || c == ']' || c == '|' || c == '=' || c == ';' || c == '#' || c == '\r' || c == '\n')
                c = ' ';
        return TrimCopy(a_name);
    }

    static void SavePresetFromState(const std::string& a_rawName)
    {
        auto& state = ForgeState::Get();
        const std::string name = SanitizePresetName(a_rawName);

        std::lock_guard lock(state.mutex);
        if (name.empty())
        {
            state.SetResult("请先输入预设名称。", true);
            return;
        }

        Preset p;
        p.name     = name;
        p.itemName = SanitizePresetName(state.customItemName);
        p.charge   = state.maxCharge;
        bool typeKnown = state.targetHasType;
        p.isWeapon = state.targetIsWeapon;

        int skipped = 0;
        for (const auto& s : state.slots)
        {
            if (!s.active || s.effectFormID == 0) continue;
            auto* form = RE::TESForm::LookupByID(s.effectFormID);
            auto* file = form ? form->GetFile(0) : nullptr;
            if (!file) { ++skipped; continue; }   // runtime-created effects can't be saved

            if (!typeKnown) { p.isWeapon = s.isWeapon; typeKnown = true; }

            PresetSlot ps;
            ps.plugin  = file->GetFilename();
            ps.localID = file->IsLight() ? (s.effectFormID & 0xFFF) : (s.effectFormID & 0xFFFFFF);
            ps.mag     = s.magnitude;
            ps.dur     = s.duration;
            ps.area    = s.area;
            p.slots.push_back(std::move(ps));
        }

        if (p.slots.empty())
        {
            state.SetResult("没有可保存的内容：请先为至少一个槽位添加附魔。", true);
            return;
        }

        bool replaced = false;
        for (auto& existing : g_presets)
        {
            if (existing.name == p.name) { existing = p; replaced = true; break; }
        }
        if (!replaced) g_presets.push_back(p);

        if (!SavePresetsFile())
        {
            state.SetResult("错误：无法写入 EnchantmentForge_Presets.ini", true);
            return;
        }

        std::vector<std::string> names;
        for (const auto& pr : g_presets) names.push_back(pr.name);
        state.presetNames = std::move(names);
        for (int i = 0; i < static_cast<int>(state.presetNames.size()); ++i)
            if (state.presetNames[i] == p.name) state.selectedPreset = i;

        std::string msg = (replaced ? "已更新预设“" : "已保存预设“") + p.name + "”（" + std::to_string(p.slots.size()) + " 个附魔）";
        if (skipped > 0) msg += "，跳过 " + std::to_string(skipped) + " 个运行时效果";
        state.SetResult(msg + ".");
    }

    static void LoadPresetIntoState(const std::string& a_name)
    {
        auto& state = ForgeState::Get();
        auto* dh    = RE::TESDataHandler::GetSingleton();

        const Preset* preset = nullptr;
        for (const auto& p : g_presets)
            if (p.name == a_name) { preset = &p; break; }

        std::lock_guard lock(state.mutex);
        if (!preset || !dh)
        {
            state.SetResult("未找到预设。", true);
            return;
        }

        if (state.targetHasType && state.targetIsWeapon != preset->isWeapon)
        {
            state.SetResult(std::string("“") + preset->name + "”是一个 " + (preset->isWeapon ? "武器" : "护甲/首饰") +
                " 预设。请先选择一个 " + (preset->isWeapon ? "武器" : "护甲或首饰") + " 物品。", true);
            return;
        }

        state.EnforceTargetType(preset->isWeapon);
        for (auto& s : state.slots) s = Slot{};

        int loaded = 0, missing = 0;
        for (const auto& ps : preset->slots)
        {
            const RE::FormID fid = dh->LookupFormID(ps.localID, ps.plugin);
            auto* mgef = fid ? RE::TESForm::LookupByID<RE::EffectSetting>(fid) : nullptr;
            if (!mgef || loaded >= 5) { ++missing; continue; }

            auto& slot        = state.slots[loaded];
            slot.active       = true;
            slot.effectFormID = fid;
            slot.isWeapon     = preset->isWeapon;
            slot.magnitude    = ps.mag;
            slot.duration     = ps.dur;
            slot.area         = ps.area;
            if (const auto* ce = FindCatalogEffect(state, fid))
            {
                slot.label      = ce->name;
                slot.rawDesc    = ce->description;
                slot.defaultMag = ce->defaultMag;
                slot.defaultDur = ce->defaultDur;
            }
            else
            {
                slot.label      = mgef->GetFullName() ? mgef->GetFullName() : "效果";
                slot.rawDesc    = mgef->magicItemDescription.c_str() ? mgef->magicItemDescription.c_str() : "";
                slot.defaultMag = ps.mag > 0.f ? ps.mag : 25.f;
                slot.defaultDur = ps.dur;
            }
            ApplySlotFlags(slot, mgef);
            state.ClampSlot(slot);
            ++loaded;
        }

        std::memset(state.customItemName, 0, sizeof(state.customItemName));
        if (!preset->itemName.empty())
            std::snprintf(state.customItemName, sizeof(state.customItemName), "%s", preset->itemName.c_str());
        if (preset->charge > 0.f)
            state.maxCharge = std::clamp(preset->charge, 500.f, 20000.f);
        state.selectedSlot = loaded < 5 ? loaded : 0;

        std::string msg = "已加载预设“" + preset->name + "”（" + std::to_string(loaded) + " 个附魔）";
        if (missing > 0) msg += "，" + std::to_string(missing) + " 个效果不在你的加载顺序中";
        state.SetResult(msg + ".", missing > 0 && loaded == 0);
    }

    static void DeletePreset(const std::string& a_name)
    {
        auto& state = ForgeState::Get();
        auto before = g_presets.size();
        std::erase_if(g_presets, [&](const Preset& p) { return p.name == a_name; });
        if (g_presets.size() == before)
        {
            std::lock_guard lock(state.mutex);
            state.SetResult("未找到预设。", true);
            return;
        }
        SavePresetsFile();
        PublishPresetNames();
        std::lock_guard lock(state.mutex);
        state.SetResult("已删除预设“" + a_name + "”。");
    }

    // -----------------------------------------------------------------------
    // Earned Mode helpers: gold + filled soul gems in the player's inventory
    // -----------------------------------------------------------------------
    static constexpr RE::FormID kGoldFormID = 0x0000000F;

    // Only gems whose BASE form is filled (vanilla "Petty Soul Gem (Filled)" etc.).
    // Reusable gems that store their soul in ExtraSoul (Azura's Star, Black Star) are never consumed.
    static bool IsConsumableFilledGem(RE::TESBoundObject* a_obj) noexcept
    {
        auto* gem = a_obj ? a_obj->As<RE::TESSoulGem>() : nullptr;
        return gem && gem->GetContainedSoul() != RE::SOUL_LEVEL::kNone;
    }

    static void RefreshResourcesInternal()
    {
        auto& state  = ForgeState::Get();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        int gold = 0;
        int gems = 0;
        auto inv = player->GetInventory([](RE::TESBoundObject& a_obj) {
            return a_obj.GetFormID() == kGoldFormID || IsConsumableFilledGem(&a_obj);
        });
        for (const auto& [obj, data] : inv)
        {
            if (!obj || data.first <= 0) continue;
            if (obj->GetFormID() == kGoldFormID) gold += data.first;
            else                                 gems += data.first;
        }

        float skill = 15.0f;
        if (auto* avo = player->AsActorValueOwner())
            skill = avo->GetActorValue(RE::ActorValue::kEnchanting);

        std::lock_guard lock(state.mutex);
        state.playerGold           = gold;
        state.playerFilledSoulGems = gems;
        state.playerEnchantSkill   = skill;
    }



    // Removes a_count filled soul gems, smallest souls first. Returns how many were removed.
    static int ConsumeSoulGems(RE::PlayerCharacter* a_player, int a_count)
    {
        if (a_count <= 0) return 0;

        auto inv = a_player->GetInventory([](RE::TESBoundObject& a_obj) { return IsConsumableFilledGem(&a_obj); });
        std::vector<std::pair<RE::TESBoundObject*, int>> gems;
        for (const auto& [obj, data] : inv)
            if (obj && data.first > 0)
                gems.emplace_back(obj, data.first);

        std::sort(gems.begin(), gems.end(), [](const auto& a, const auto& b) {
            return a.first->As<RE::TESSoulGem>()->GetContainedSoul() < b.first->As<RE::TESSoulGem>()->GetContainedSoul();
        });

        int removed = 0;
        for (auto& [obj, have] : gems)
        {
            if (removed >= a_count) break;
            int take = (std::min)(have, a_count - removed);
            a_player->RemoveItem(obj, take, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            removed += take;
        }
        return removed;
    }

    // Finds the ExtraDataList of the equipped instance of a_formID (right/left hand or worn armor)
    static RE::ExtraDataList* FindWornExtraList(RE::PlayerCharacter* a_player, RE::FormID a_formID, RE::TESBoundObject** a_outObj)
    {
        auto* invChanges = a_player->GetInventoryChanges(false);
        if (!invChanges || !invChanges->entryList) return nullptr;

        for (auto* entry : *invChanges->entryList)
        {
            if (!entry || !entry->object || entry->object->GetFormID() != a_formID || !entry->extraLists)
                continue;
            for (auto* xList : *entry->extraLists)
            {
                if (xList && (xList->HasType(RE::ExtraDataType::kWorn) || xList->HasType(RE::ExtraDataType::kWornLeft)))
                {
                    if (a_outObj) *a_outObj = entry->object;
                    return xList;
                }
            }
        }
        return nullptr;
    }

    static void ExecuteNativeForge()
    {
        auto& state  = ForgeState::Get();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        std::unique_lock lock(state.mutex);

        const bool inPlace = state.replaceEquipped && state.targetFromEquipped;

        // If user enabled "Roll new random item on Forge", roll a fresh item from the chosen category!
        if (!inPlace && state.rollRandomOnForge && state.randomCategoryMode != ItemCategory::All)
        {
            RollRandomItemInternal(state, state.randomCategoryMode);
        }

        auto* baseObj = RE::TESForm::LookupByID<RE::TESBoundObject>(state.targetBaseFormID);
        if (!baseObj)
        {
            state.SetResult("错误：请先选择一个基础物品或随机分类！", true);
            return;
        }

        const bool isTargetWeapon = baseObj->IsWeapon();
        state.EnforceTargetType(isTargetWeapon);

        RE::BSTArray<RE::Effect> effects;
        for (int i = 0; i < 5; ++i)
        {
            auto& slot = state.slots[i];
            if (!slot.active) continue;

            if (slot.effectFormID == 0 && !slot.label.empty())
            {
                for (const auto& ce : state.allEffects)
                {
                    if (ce.name == slot.label && ce.isWeapon == isTargetWeapon)
                    {
                        slot.effectFormID = ce.formID;
                        slot.isWeapon     = ce.isWeapon;
                        break;
                    }
                }
            }
            if (slot.effectFormID == 0) continue;

            if (slot.isWeapon != isTargetWeapon)
                continue;

            auto* mgef = RE::TESForm::LookupByID<RE::EffectSetting>(slot.effectFormID);
            if (!mgef) continue;

            if (isTargetWeapon && !IsEffectValidForWeapon(mgef))
                continue;
            if (!isTargetWeapon && !IsEffectValidForArmor(mgef))
                continue;

            // Enforce Balanced Mode / MaxMagnitude limits even if the UI was bypassed
            state.ClampSlot(slot);

            RE::Effect eff;
            eff.baseEffect           = mgef;
            eff.effectItem.magnitude = slot.magnitude;
            eff.effectItem.duration  = slot.noDuration ? 0u : static_cast<uint32_t>(slot.duration);
            eff.effectItem.area      = slot.noArea ? 0u : static_cast<uint32_t>(slot.area);
            eff.cost                 = 0.0f;
            effects.push_back(eff);
        }

        if (effects.empty())
        {
            state.SetResult(isTargetWeapon
                ? "错误：请为此武器选择至少 1 个武器附魔！"
                : "错误：请为此物品选择至少 1 个护甲/首饰附魔！", true);
            return;
        }

        // Re-enchant in place: make sure the item is still equipped before paying anything
        RE::ExtraDataList*  wornList = nullptr;
        RE::TESBoundObject* wornObj  = nullptr;
        if (inPlace)
        {
            wornList = FindWornExtraList(player, baseObj->GetFormID(), &wornObj);
            if (!wornList || !wornObj)
            {
                state.SetResult("错误：该物品已不再装备。请刷新已装备列表后重新选择。", true);
                return;
            }
        }

        // Earned Mode: check and pay the cost
        const ForgeCost cost = state.ComputeCost();
        if (state.config.earnedMode)
        {
            lock.unlock();
            RefreshResourcesInternal();
            lock.lock();

            if (state.playerGold < cost.gold || state.playerFilledSoulGems < cost.soulGems)
            {
                state.SetResult("资源不足：需要 " + std::to_string(cost.gold) + " 金币和 " +
                    std::to_string(cost.soulGems) + " 个已充能灵魂石，你有 " +
                    std::to_string(state.playerGold) + " 金币和 " + std::to_string(state.playerFilledSoulGems) + " 个。", true);
                return;
            }
        }

        auto* createdMgr = RE::BGSCreatedObjectManager::GetSingleton();
        if (!createdMgr)
        {
            state.SetResult("错误：BGSCreatedObjectManager 不可用！", true);
            return;
        }

        RE::EnchantmentItem* ench = isTargetWeapon
            ? createdMgr->AddWeaponEnchantment(effects)
            : createdMgr->AddArmorEnchantment(effects);

        if (!ench)
        {
            state.SetResult("错误：引擎未能创建 EnchantmentItem！", true);
            return;
        }

        const uint16_t charge = isTargetWeapon
            ? static_cast<uint16_t>(state.maxCharge > 65535.f ? 65535.f : state.maxCharge)
            : 0;
        const std::string customName = state.customItemName;
        std::string finalName;

        if (inPlace)
        {
            // Swap the enchantment on the existing instance: keeps tempering, poison and any other extra data
            const bool isLeft = wornList->HasType(RE::ExtraDataType::kWornLeft);
            auto* aem = RE::ActorEquipManager::GetSingleton();
            const RE::BGSEquipSlot* equipSlot = nullptr;
            if (isTargetWeapon)
                equipSlot = RE::TESForm::LookupByID<RE::BGSEquipSlot>(isLeft ? 0x00013F43 : 0x00013F42);

            // Edit the extra data while the item is still worn: the list then always holds
            // ExtraEnchantment, so the engine never frees or merges it during the unequip below.
            wornList->RemoveByType(RE::ExtraDataType::kEnchantment);
            wornList->RemoveByType(RE::ExtraDataType::kCharge);
            wornList->Add(new RE::ExtraEnchantment(ench, charge, false));

            if (!customName.empty())
            {
                if (auto* xText = wornList->GetByType<RE::ExtraTextDisplayData>())
                    xText->SetName(customName.c_str());
                else
                    wornList->Add(new RE::ExtraTextDisplayData(customName.c_str()));
            }

            // Unequip + re-equip so the new constant effects / on-hit enchantment are applied now
            if (aem)
            {
                aem->UnequipObject(player, wornObj, wornList, 1, equipSlot, false, false, false, true);
                aem->EquipObject(player, wornObj, wornList, 1, equipSlot, false, false, false, true);
            }

            const char* shownName = nullptr;
            if (auto* xText = wornList->GetByType<RE::ExtraTextDisplayData>())
                shownName = xText->GetDisplayName(wornObj, 1.0f);
            finalName = customName.empty() ? (shownName && shownName[0] ? shownName : (baseObj->GetName() ? baseObj->GetName() : "物品")) : customName;
        }
        else
        {
            auto* extraList = CreateSafeExtraDataList();
            if (!extraList)
            {
                state.SetResult("错误：分配 ExtraDataList 失败！", true);
                return;
            }

            extraList->Add(new RE::ExtraEnchantment(ench, charge, false));

            std::string baseItemTitle = baseObj->GetName() ? baseObj->GetName() : "锻造物品";
            finalName = customName.empty() ? baseItemTitle + " [已锻造]" : customName;
            extraList->Add(new RE::ExtraTextDisplayData(finalName.c_str()));

            player->AddObjectToContainer(baseObj, extraList, 1, nullptr);
        }

        // Pay the Earned Mode cost only after the item was successfully created
        if (state.config.earnedMode)
        {
            if (cost.gold > 0)
                if (auto* gold = RE::TESForm::LookupByID<RE::TESBoundObject>(kGoldFormID))
                    player->RemoveItem(gold, cost.gold, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            ConsumeSoulGems(player, cost.soulGems);
            state.pendingResourceRefresh = true;
        }

        if (state.config.grantEnchantingXP && state.config.xpPerEnchantment > 0.0f)
        {
            player->AddSkillExperience(RE::ActorValue::kEnchanting,
                state.config.xpPerEnchantment * static_cast<float>(effects.size()));
        }

        RE::PlaySound("UISmithingItemCreate");

        std::string msg = inPlace
            ? "成功！已在原地重新附魔“" + finalName + "”（" + std::to_string(effects.size()) + " 个附魔）！"
            : "成功！已将“" + finalName + "”（" + std::to_string(effects.size()) + " 个附魔）加入背包！";
        if (state.config.earnedMode && (cost.gold > 0 || cost.soulGems > 0))
            msg += " 已支付 " + std::to_string(cost.gold) + " 金币 + " + std::to_string(cost.soulGems) + " 个灵魂石。";
        RE::SendHUDMessage::ShowHUDMessage(msg.c_str());
        state.SetResult(msg);
        SKSE::log::info("[EF] {}", msg);

        if (inPlace)
            state.pendingRefreshEquipped = true;
    }

    void PollAndDispatch()
    {
        auto& state = ForgeState::Get();

        if (!state.catalogsBuilt && state.menuOpen.load(std::memory_order_relaxed))
        {
            BuildCatalogs();
        }

        if (state.pendingRandomRoll)
        {
            state.pendingRandomRoll = false;
            std::lock_guard lock(state.mutex);
            RollRandomItemInternal(state, static_cast<ItemCategory>(state.pendingRandomCat));
        }

        if (state.pendingRefreshEquipped)
        {
            state.pendingRefreshEquipped = false;
            RefreshEquippedItemsInternal();
        }

        if (state.pendingBaseCapture)
        {
            state.pendingBaseCapture = false;
            CaptureBaseItem(state.pendingBaseSlot);
        }

        if (state.pendingExtract)
        {
            state.pendingExtract = false;
            const uint32_t fid = state.pendingExtractFormID;
            state.pendingExtractFormID = 0;
            if (fid != 0)
                ExtractEnchantmentFromForm(fid);
            else
                ExtractEnchantment(state.pendingExtractSlot);
        }

        if (state.pendingRemoveEnchant)
        {
            state.pendingRemoveEnchant = false;
            const uint32_t fid = state.pendingRemoveFormID;
            state.pendingRemoveFormID = 0;
            if (fid != 0)
            {
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (player)
                {
                    RE::TESBoundObject* wornObj = nullptr;
                    RE::ExtraDataList* wornList = FindWornExtraList(player, fid, &wornObj);
                    if (!wornList || !wornObj)
                    {
                        std::lock_guard lock(state.mutex);
                        state.SetResult("错误：该物品已不再装备。请刷新已装备列表后重试。", true);
                    }
                    else if (wornList->HasQuestObjectAlias())
                    {
                        std::lock_guard lock(state.mutex);
                        state.SetResult("无法移除附魔：任务物品无法安全地被移除附魔。", true);
                    }
                    else if (!wornList->HasType(RE::ExtraDataType::kEnchantment))
                    {
                        auto* ef = wornObj->As<RE::TESEnchantableForm>();
                        std::lock_guard lock(state.mutex);
                        if (ef && ef->formEnchanting)
                            state.SetResult("此物品只有内置基础附魔，无法安全移除。", true);
                        else
                            state.SetResult("此物品没有可移除的玩家自制附魔。", true);
                    }
                    else
                    {
                        const bool isLeft = wornList->HasType(RE::ExtraDataType::kWornLeft);
                        auto* aem = RE::ActorEquipManager::GetSingleton();
                        const RE::BGSEquipSlot* equipSlot = nullptr;
                        if (wornObj->IsWeapon())
                            equipSlot = RE::TESForm::LookupByID<RE::BGSEquipSlot>(isLeft ? 0x00013F43 : 0x00013F42);

                        if (!aem)
                        {
                            std::lock_guard lock(state.mutex);
                            state.SetResult("错误：无法重新装备该物品，未作任何更改。", true);
                            return;
                        }

                        // Unequip first, while the list still holds ExtraEnchantment: with only kWorn left in it
                        // the engine would free the list during the unequip and we would use a dead pointer.
                        aem->UnequipObject(player, wornObj, wornList, 1, equipSlot, false, false, false, true);

                        // Make sure the list is still in the inventory and really unequipped before touching it
                        bool stillThere = false;
                        if (auto* invChanges = player->GetInventoryChanges(false); invChanges && invChanges->entryList)
                        {
                            for (auto* entry : *invChanges->entryList)
                            {
                                if (!entry || entry->object != wornObj || !entry->extraLists) continue;
                                for (auto* xList : *entry->extraLists)
                                    if (xList == wornList) stillThere = true;
                            }
                        }
                        if (!stillThere || !wornList->HasType(RE::ExtraDataType::kEnchantment) ||
                            wornList->HasType(RE::ExtraDataType::kWorn) || wornList->HasType(RE::ExtraDataType::kWornLeft))
                        {
                            RefreshEquippedItemsInternal();
                            std::lock_guard lock(state.mutex);
                            state.SetResult("错误：无法卸下该物品，其附魔未被移除。", true);
                            return;
                        }

                        // Only the player-made enchantment + charge go; tempering (kHealth) and custom name (kTextDisplayData) stay.
                        wornList->RemoveByType(RE::ExtraDataType::kEnchantment);
                        wornList->RemoveByType(RE::ExtraDataType::kCharge);
                        aem->EquipObject(player, wornObj, wornList, 1, equipSlot, false, false, false, true);

                        const char* shownName = nullptr;
                        if (auto* xText = wornList->GetByType<RE::ExtraTextDisplayData>())
                            shownName = xText->GetDisplayName(wornObj, 1.0f);
                        const std::string itemName = (shownName && shownName[0]) ? shownName
                            : (wornObj->GetName() && wornObj->GetName()[0] ? wornObj->GetName() : "物品");

                        auto* ef = wornObj->As<RE::TESEnchantableForm>();
                        const bool hasBase = (ef && ef->formEnchanting != nullptr);

                        RefreshEquippedItemsInternal();
                        std::lock_guard lock(state.mutex);
                        state.SetResult(hasBase
                            ? "已从 " + itemName + " 移除玩家自制附魔（内置基础附魔保留；强化与自定义名称保留）。"
                            : "已从 " + itemName + " 移除玩家自制附魔（强化与自定义名称保留）。");
                    }
                }
            }
        }

        if (state.pendingForge)
        {
            state.pendingForge = false;
            ExecuteNativeForge();
        }

        if (state.pendingPresetOp != ForgeState::PresetOp::None)
        {
            const auto op = state.pendingPresetOp;
            std::string name;
            {
                std::lock_guard lock(state.mutex);
                name = state.pendingPresetName;
                state.pendingPresetOp = ForgeState::PresetOp::None;
            }
            if (!g_presetsLoaded) LoadPresetsFile();
            switch (op)
            {
            case ForgeState::PresetOp::Save:   SavePresetFromState(name); break;
            case ForgeState::PresetOp::Load:   LoadPresetIntoState(name); break;
            case ForgeState::PresetOp::Delete: DeletePreset(name);        break;
            default: break;
            }
        }

        if (state.pendingResourceRefresh)
        {
            state.pendingResourceRefresh = false;
            if (state.config.earnedMode || state.config.balancedSkillScaling || state.config.costSkillScaling)
                RefreshResourcesInternal();
        }
    }

    void OnDataLoaded()
    {
        BuildCatalogs();
        LoadPresetsFile();
    }


} // namespace EF::Papyrus
