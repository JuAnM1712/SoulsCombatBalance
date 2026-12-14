// SoulsCombatBalance - SKSE plugin
// Copyright (C) 2026 JuAnM1712
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.
//
// Built with CommonLibSSE-NG (GPL-3.0-or-later). See THIRD_PARTY_NOTICES.txt.
//
// How it works (made for the Adept / normal difficulty):
//  1) The game's own difficulty settings (game settings) are set at startup:
//       fDiffMultHPToPCN = BaseIncomingMult  -> base for the damage the player RECEIVES. It applies to
//                                               everything, including damage with no attacker (traps, environment)
//       fDiffMultHPByPCN = OutgoingMult      -> damage the player DEALS, from every source (spells included)
//  2) A hook on the player's HandleHealthDamage adjusts every hit that HAS an attacker, per enemy type:
//       melee, arrows, claws, bites AND spells / dragon breath (dragon breath was seen going through this
//       same function, with the dragon as the attacker; direct-damage spells are expected to do the same).
//       finalMult = TypeMult / BaseIncomingMult   (so the final result is TypeMult)

#include "pch.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace
{
    constexpr auto kIniPath = "Data/SKSE/Plugins/SoulsCombatBalance.ini";

    struct Category
    {
        std::string              name;
        std::vector<std::string> keywords;  // actor keywords (editor IDs); any match counts
        float                    incoming{ 1.0f };
    };

    struct Config
    {
        bool  enabled = true;
        bool  debugLog = false;
        float baseIncoming = 2.0f;      // applied to fDiffMultHPToPCN (all sources)
        float outgoing = 0.75f;         // applied to fDiffMultHPByPCN (all sources)
        float defaultIncoming = 1.0f;   // for enemies that match no category
        std::vector<Category> categories;
    };

    Config g_cfg;

    void SetupLog()
    {
        auto path = SKSE::log::log_directory();
        if (!path) {
            return;
        }
        *path /= "SoulsCombatBalance.log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
        auto logger = std::make_shared<spdlog::logger>("global log", std::move(sink));
        spdlog::set_default_logger(std::move(logger));
        spdlog::set_level(spdlog::level::info);
        spdlog::flush_on(spdlog::level::info);
    }

    std::string Trim(std::string s)
    {
        const char* ws = " \t\r\n";
        s.erase(0, s.find_first_not_of(ws));
        s.erase(s.find_last_not_of(ws) + 1);
        return s;
    }

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    void SetDefaultCategories()
    {
        g_cfg.categories = {
            { "Dragon", { "ActorTypeDragon" }, 2.0f },
            { "Large", { "ActorTypeGiant", "ActorTypeTroll" }, 2.0f },
            { "DaedraAndAutomata", { "ActorTypeDaedra", "ActorTypeDwarven" }, 2.5f },
            { "Humanoid", { "ActorTypeNPC", "ActorTypeUndead" }, 2.75f },
            { "Animal", { "ActorTypeAnimal" }, 1.5f },
        };
    }

    // Creates the .ini on first run.
    void WriteDefaultIni()
    {
        std::filesystem::create_directories(std::filesystem::path(kIniPath).parent_path());
        std::ofstream out(kIniPath, std::ios::trunc);
        out << "; SoulsCombatBalance - settings (auto-generated on first run)\n"
               "; Made for the normal difficulty (Adept). Other difficulties add their own multipliers on top.\n"
               "\n"
               "[General]\n"
               "bEnableMod=1\n"
               "; 1 = writes every hit (attacker, category, damage) to SoulsCombatBalance.log, to help tuning\n"
               "bEnableDebugLog=0\n"
               "\n"
               "; Base for the damage the player RECEIVES (game setting fDiffMultHPToPCN).\n"
               "; It applies to everything, including damage with no attacker (traps, environment).\n"
               "; Attacks that have an attacker (weapons, arrows, spells, dragon breath) are then adjusted\n"
               "; to the per-type value of the categories below.\n"
               "fBaseIncomingMult=2.0\n"
               "; Damage the player DEALS, from ALL sources (including spells). Game setting fDiffMultHPByPCN.\n"
               "fOutgoingMult=0.75\n"
               "; Final multiplier for attackers that match no category below\n"
               "fDefaultIncomingMult=1.0\n"
               "\n"
               "; Categories are checked from top to bottom; the first one that matches wins.\n"
               "; Keywords = comma separated actor keywords (the creature's race or base keywords).\n"
               "; fIncomingMult = FINAL multiplier for everything that attacker does to you\n"
               ";   (weapons, claws, bites, arrows, spells, dragon breath).\n"
               "; You can add more [Category.Name] sections or reorder them.\n";
        for (const auto& c : g_cfg.categories) {
            out << "\n[Category." << c.name << "]\nKeywords=";
            for (std::size_t i = 0; i < c.keywords.size(); ++i) {
                out << (i ? "," : "") << c.keywords[i];
            }
            out << "\nfIncomingMult=" << c.incoming << "\n";
        }
    }

    struct Section
    {
        std::string                                      name;
        std::vector<std::pair<std::string, std::string>> kv;
    };

    std::vector<Section> ParseIni(const char* path)
    {
        std::vector<Section> sections;
        std::ifstream        file(path);
        std::string          line;
        while (std::getline(file, line)) {
            line = Trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#') {
                continue;
            }
            if (line[0] == '[') {
                const auto end = line.find(']');
                sections.push_back({ Trim(line.substr(1, end == std::string::npos ? std::string::npos : end - 1)), {} });
                continue;
            }
            const auto eq = line.find('=');
            if (eq == std::string::npos || sections.empty()) {
                continue;
            }
            sections.back().kv.emplace_back(Lower(Trim(line.substr(0, eq))), Trim(line.substr(eq + 1)));
        }
        return sections;
    }

    bool ToBool(const std::string& v)
    {
        const auto l = Lower(v);
        return l == "1" || l == "true" || l == "yes";
    }

    std::vector<std::string> SplitList(const std::string& v)
    {
        std::vector<std::string> out;
        std::string              cur;
        for (char ch : v) {
            if (ch == ',') {
                if (!Trim(cur).empty()) {
                    out.push_back(Trim(cur));
                }
                cur.clear();
            } else {
                cur += ch;
            }
        }
        if (!Trim(cur).empty()) {
            out.push_back(Trim(cur));
        }
        return out;
    }

    void LoadConfig()
    {
        SetDefaultCategories();

        if (!std::filesystem::exists(kIniPath)) {
            WriteDefaultIni();
            spdlog::info("created default {}", kIniPath);
            return;
        }

        std::vector<Category> loaded;
        for (const auto& sec : ParseIni(kIniPath)) {
            const auto secName = Lower(sec.name);
            try {
                if (secName == "general") {
                    for (const auto& [k, v] : sec.kv) {
                        if (k == "benablemod") g_cfg.enabled = ToBool(v);
                        else if (k == "benabledebuglog") g_cfg.debugLog = ToBool(v);
                        else if (k == "fbaseincomingmult") g_cfg.baseIncoming = std::stof(v);
                        else if (k == "foutgoingmult") g_cfg.outgoing = std::stof(v);
                        else if (k == "fdefaultincomingmult") g_cfg.defaultIncoming = std::stof(v);
                    }
                } else if (secName.rfind("category.", 0) == 0) {
                    Category c;
                    c.name = sec.name.substr(9);
                    for (const auto& [k, v] : sec.kv) {
                        if (k == "keywords") c.keywords = SplitList(v);
                        else if (k == "fincomingmult") c.incoming = std::stof(v);
                    }
                    if (!c.keywords.empty()) {
                        loaded.push_back(std::move(c));
                    }
                }
            } catch (...) {
                spdlog::warn("invalid value in section [{}] of the .ini", sec.name);
            }
        }
        if (!loaded.empty()) {
            g_cfg.categories = std::move(loaded);
        }

        if (g_cfg.baseIncoming < 0.01f) {
            spdlog::warn("fBaseIncomingMult too small, using 1.0");
            g_cfg.baseIncoming = 1.0f;
        }
        spdlog::info("config: enabled={} debug={} base={} outgoing={} default={} categories={}",
            g_cfg.enabled, g_cfg.debugLog, g_cfg.baseIncoming, g_cfg.outgoing, g_cfg.defaultIncoming, g_cfg.categories.size());
    }

    bool HasAnyKeyword(RE::Actor* a_actor, const std::vector<std::string>& a_keywords)
    {
        const auto* race = a_actor->GetRace();
        for (const auto& kw : a_keywords) {
            if (a_actor->HasKeywordByEditorID(kw)) {
                return true;
            }
            if (race && race->HasKeywordString(kw)) {
                return true;
            }
        }
        return false;
    }

    // The game applies the health loss by itself: changing the damage passed to HandleHealthDamage has no
    // effect on the real health (confirmed with the debug log). So instead of changing the argument, the hook
    // lets the original run untouched and then adds/removes the DIFFERENCE directly on the player's health.
    void QueueHealthAdjust(RE::ActorHandle a_handle, float a_delta)
    {
        auto* tasks = SKSE::GetTaskInterface();
        if (!tasks) {
            return;
        }
        // runs on the game's main thread, after the current hit was processed
        tasks->AddTask([a_handle, a_delta]() {
            auto actor = a_handle.get();
            if (!actor) {
                return;
            }
            auto*       avo = actor->AsActorValueOwner();
            const float hpBefore = avo->GetActorValue(RE::ActorValue::kHealth);
            if (hpBefore <= 0.0f) {
                return;  // already dead: never bring the player back
            }
            if (a_delta < 0.0f) {
                avo->DamageActorValue(RE::ActorValue::kHealth, -a_delta);  // extra damage
            } else {
                avo->RestoreActorValue(RE::ActorValue::kHealth, a_delta);  // less damage than the game dealt
            }
            if (g_cfg.debugLog) {
                spdlog::info("    health adjusted by {:+.2f}: {:.2f} -> {:.2f}", a_delta, hpBefore,
                    avo->GetActorValue(RE::ActorValue::kHealth));
            }
        });
    }

    // Hook: PlayerCharacter::HandleHealthDamage(attacker, damage)
    struct PlayerDamageHook
    {
        static void Thunk(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage)
        {
            // the original always receives the original damage
            func(a_this, a_attacker, a_damage);

            if (!g_cfg.enabled || !a_this) {
                return;
            }

            if (a_attacker && a_attacker != a_this) {
                const Category* cat = nullptr;
                float           mult = g_cfg.defaultIncoming;
                const char*     category = "Default";
                for (const auto& c : g_cfg.categories) {
                    if (HasAnyKeyword(a_attacker, c.keywords)) {
                        cat = &c;
                        mult = c.incoming;
                        category = c.name.c_str();
                        break;
                    }
                }
                (void)cat;

                // a_damage is negative (health lost). The game already applied it with the base multiplier.
                const float ratio = mult / g_cfg.baseIncoming;
                const float delta = a_damage * (ratio - 1.0f);  // negative = extra damage, positive = give back
                if (g_cfg.debugLog) {
                    spdlog::info("hit by '{}' [{}]: game damage {:.2f}, wanted x{:.3f}, adjustment {:+.2f}",
                        a_attacker->GetName(), category, a_damage, ratio, delta);
                }
                if (std::fabs(delta) >= 0.01f) {
                    QueueHealthAdjust(a_this->GetHandle(), delta);
                }
            } else if (g_cfg.debugLog && std::fabs(a_damage) >= 0.05f) {
                spdlog::info("damage with NO attacker ({}): {:.2f} (base multiplier only)",
                    a_attacker ? "attacker is the player" : "attacker is null", a_damage);
            }
        }

        static inline REL::Relocation<decltype(Thunk)> func;

        static void Install()
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_PlayerCharacter[0] };
            func = vtbl.write_vfunc(0x104, Thunk);
            spdlog::info("hook installed (PlayerCharacter::HandleHealthDamage)");
        }
    };

    void SetGameSetting(const char* a_name, float a_value)
    {
        auto* collection = RE::GameSettingCollection::GetSingleton();
        auto* setting = collection ? collection->GetSetting(a_name) : nullptr;
        if (!setting) {
            spdlog::warn("game setting {} not found", a_name);
            return;
        }
        const float old = setting->GetFloat();
        setting->data.f = a_value;
        spdlog::info("{}: {} -> {}", a_name, old, a_value);
    }

    void OnMessage(SKSE::MessagingInterface::Message* a_msg)
    {
        if (a_msg->type == SKSE::MessagingInterface::kDataLoaded && g_cfg.enabled) {
            SetGameSetting("fDiffMultHPToPCN", g_cfg.baseIncoming);
            SetGameSetting("fDiffMultHPByPCN", g_cfg.outgoing);
        }
    }
}

SKSE_PLUGIN_LOAD(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    SetupLog();
    LoadConfig();

    if (!g_cfg.enabled) {
        spdlog::info("mod disabled in the .ini");
        return true;
    }

    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);

    if (REL::Module::IsVR()) {
        spdlog::warn("Skyrim VR is not supported by the damage hook; only the game settings will be applied");
    } else {
        PlayerDamageHook::Install();
    }

    spdlog::info("SoulsCombatBalance loaded");
    return true;
}
