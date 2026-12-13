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
// Built with CommonLibSSE-NG (GPL-3.0-or-later) and the SKSE Menu Framework
// header (MIT). See THIRD_PARTY_NOTICES.txt.

#include "pch.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "SKSEMenuFramework.h"

namespace
{
    constexpr auto kIniPath = "Data/SKSE/Plugins/SoulsCombatBalance.ini";

    struct Category
    {
        std::string                  name;
        std::vector<std::string>     keywords;     // actor keywords (editor IDs)
        std::vector<RE::BGSKeyword*> keywordPtrs;  // keywords resolved at data load
        std::vector<std::string>     names;        // actor names, lowercase, exact match
        std::vector<std::string>     races;        // "Plugin.esp|0xFormID" of a race
        std::vector<RE::FormID>      raceIDs;      // races resolved at data load
        float                        incoming{ 1.0f };   // final multiplier for damage the player receives
        float                        outgoing{ -1.0f };  // final multiplier for damage the player deals (<0 = use global)
    };

    struct Config
    {
        bool                  enabled = true;
        bool                  debugLog = false;
        float                 baseIncoming = 2.0f;     // applied to fDiffMultHPToPC*
        float                 outgoing = 0.75f;        // applied to fDiffMultHPByPC*
        float                 defaultIncoming = 1.5f;  // attackers that match no category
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

    // ------------------------------------------------------------------ text helpers
    std::string Trim(std::string s)
    {
        const char* ws = " \t\r\n";
        const auto  first = s.find_first_not_of(ws);
        if (first == std::string::npos) {
            return {};
        }
        s.erase(0, first);
        s.erase(s.find_last_not_of(ws) + 1);
        return s;
    }

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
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

    std::string JoinList(const std::vector<std::string>& v)
    {
        std::string out;
        for (std::size_t i = 0; i < v.size(); ++i) {
            out += (i ? "," : "");
            out += v[i];
        }
        return out;
    }

    bool ToBool(const std::string& v)
    {
        const auto l = Lower(v);
        return l == "1" || l == "true" || l == "yes";
    }

    std::string FormatFloat(float v)
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(v));
        return buf;
    }

    // ------------------------------------------------------------------ default config + .ini
    void SetDefaultCategories()
    {
        g_cfg.categories.clear();
        auto add = [](const char* name, std::vector<std::string> kw, std::vector<std::string> names, std::vector<std::string> races, float mult) {
            Category c;
            c.name = name;
            c.keywords = std::move(kw);
            c.names = std::move(names);
            c.races = std::move(races);
            c.incoming = mult;
            g_cfg.categories.push_back(std::move(c));
        };

        add("Dragon", { "ActorTypeDragon" }, {}, {}, 2.0f);
        add("Large", {}, {}, { "Skyrim.esm|0x131F5", "Skyrim.esm|0x1320A", "Skyrim.esm|0x1320B" }, 2.0f);
        add("Werebeasts", {}, { "werewolf", "werebear" }, { "Skyrim.esm|0xCDD84", "Dragonborn.esm|0x1E17B" }, 2.0f);
        add("LargeBeasts", {}, { "bear", "cave bear", "snow bear", "sabre cat", "snowy sabre cat" },
            { "Skyrim.esm|0x131E7", "Skyrim.esm|0x131E8", "Skyrim.esm|0x131E9", "Skyrim.esm|0x13200", "Skyrim.esm|0x13201" }, 1.75f);
        add("DaedraAndAutomata", { "ActorTypeDaedra", "ActorTypeDwarven" }, {}, {}, 2.5f);
        add("Humanoid", { "ActorTypeNPC", "ActorTypeUndead" }, {}, {}, 2.75f);
        add("Animal", { "ActorTypeAnimal" }, {}, {}, 1.5f);
    }

    void WriteDefaultIni()
    {
        std::filesystem::create_directories(std::filesystem::path(kIniPath).parent_path());
        std::ofstream out(kIniPath, std::ios::trunc);
        out << "; SoulsCombatBalance - settings (auto-generated on first run)\n"
               "; You can also change the main values in-game with the SKSE Menu Framework (optional mod).\n"
               "\n"
               "[General]\n"
               "bEnableMod=1\n"
               "; 1 = writes hits (attacker, race, category, damage) to SoulsCombatBalance.log, to help tuning.\n"
               "bEnableDebugLog=0\n"
               "\n"
               "; Base for the damage the player RECEIVES (difficulty game settings).\n"
               "; Attacks that have an attacker are then adjusted to the per-type value below.\n"
               "fBaseIncomingMult=2.00\n"
               "; Damage the player DEALS, from ALL sources (including spells).\n"
               "fOutgoingMult=0.75\n"
               "; Final multiplier for attackers that match no category below\n"
               "fDefaultIncomingMult=1.50\n"
               "\n"
               "; Categories are checked from top to bottom; the first one that matches wins.\n"
               "; A category matches an actor if ANY of these is true:\n"
               ";   Keywords = comma separated actor keywords\n"
               ";   Names    = comma separated actor names (case-insensitive)\n"
               ";   Races    = comma separated races as Plugin.esp|0xFormID\n"
               "; fIncomingMult = FINAL multiplier for everything that attacker does to you.\n"
               "; fOutgoingMult (optional) = FINAL multiplier for the damage YOU deal to that type of enemy.\n";
        for (const auto& c : g_cfg.categories) {
            out << "\n[Category." << c.name << "]\n";
            if (!c.keywords.empty()) out << "Keywords=" << JoinList(c.keywords) << "\n";
            if (!c.names.empty()) out << "Names=" << JoinList(c.names) << "\n";
            if (!c.races.empty()) out << "Races=" << JoinList(c.races) << "\n";
            out << "fIncomingMult=" << FormatFloat(c.incoming) << "\n";
            if (c.outgoing >= 0.0f) out << "fOutgoingMult=" << FormatFloat(c.outgoing) << "\n";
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

    void UpdateIniValue(const std::string& a_section, const std::string& a_key, const std::string& a_value)
    {
        std::vector<std::string> lines;
        {
            std::ifstream in(kIniPath);
            std::string   line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                lines.push_back(line);
            }
        }

        const auto wantSection = Lower(a_section);
        const auto wantKey = Lower(a_key);
        const auto newLine = a_key + "=" + a_value;

        bool        inSection = false;
        bool        sectionFound = false;
        bool        replaced = false;
        std::size_t lastInSection = 0;
        for (std::size_t i = 0; i < lines.size() && !replaced; ++i) {
            const auto t = Trim(lines[i]);
            if (!t.empty() && t[0] == '[') {
                const auto end = t.find(']');
                inSection = (Lower(Trim(t.substr(1, end == std::string::npos ? std::string::npos : end - 1))) == wantSection);
                if (inSection) {
                    sectionFound = true;
                    lastInSection = i;
                }
                continue;
            }
            if (!inSection) {
                continue;
            }
            if (!t.empty()) {
                lastInSection = i;
            }
            const auto eq = t.find('=');
            if (!t.empty() && t[0] != ';' && t[0] != '#' && eq != std::string::npos &&
                Lower(Trim(t.substr(0, eq))) == wantKey) {
                lines[i] = newLine;
                replaced = true;
            }
        }

        if (!replaced) {
            if (sectionFound) {
                lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(lastInSection) + 1, newLine);
            } else {
                lines.push_back("");
                lines.push_back("[" + a_section + "]");
                lines.push_back(newLine);
            }
        }

        std::ofstream out(kIniPath, std::ios::trunc);
        for (const auto& l : lines) {
            out << l << "\n";
        }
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
                        else if (k == "names") {
                            c.names = SplitList(v);
                            for (auto& n : c.names) n = Lower(n);
                        } else if (k == "races") c.races = SplitList(v);
                        else if (k == "fincomingmult") c.incoming = std::stof(v);
                        else if (k == "foutgoingmult") c.outgoing = std::stof(v);
                    }
                    if (!c.keywords.empty() || !c.names.empty() || !c.races.empty()) {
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
        if (g_cfg.outgoing < 0.01f) {
            spdlog::warn("fOutgoingMult too small, using 0.01");
            g_cfg.outgoing = 0.01f;
        }
        spdlog::info("config: enabled={} debug={} base={} outgoing={} default={} categories={}",
            g_cfg.enabled, g_cfg.debugLog, g_cfg.baseIncoming, g_cfg.outgoing, g_cfg.defaultIncoming, g_cfg.categories.size());
    }

    // ------------------------------------------------------------------ matching
    std::string RaceKey(const RE::TESRace* a_race)
    {
        if (!a_race) {
            return "none";
        }
        const auto* file = a_race->GetFile(0);
        char        buf[32];
        std::snprintf(buf, sizeof(buf), "|0x%X", static_cast<unsigned>(a_race->GetLocalFormID()));
        return std::string(file ? std::string(file->GetFilename()) : "?") + buf;
    }

    RE::BGSKeyword* ResolveKeywordForm(const std::string& a_edid)
    {
        auto* handler = RE::TESDataHandler::GetSingleton();
        if (!handler) {
            return nullptr;
        }
        const auto low = Lower(a_edid);
        if (low == "actortypenpc")      return handler->LookupForm<RE::BGSKeyword>(0x13794, "Skyrim.esm");
        if (low == "actortypecreature") return handler->LookupForm<RE::BGSKeyword>(0x13795, "Skyrim.esm");
        if (low == "actortypeundead")   return handler->LookupForm<RE::BGSKeyword>(0x13796, "Skyrim.esm");
        if (low == "actortypedaedra")   return handler->LookupForm<RE::BGSKeyword>(0x13797, "Skyrim.esm");
        if (low == "actortypeanimal")   return handler->LookupForm<RE::BGSKeyword>(0x13798, "Skyrim.esm");
        if (low == "actortypedwarven")  return handler->LookupForm<RE::BGSKeyword>(0x1397A, "Skyrim.esm");
        if (low == "actortypedragon")   return handler->LookupForm<RE::BGSKeyword>(0x35D59, "Skyrim.esm");

        for (auto* kw : handler->GetFormArray<RE::BGSKeyword>()) {
            if (kw && Lower(kw->GetFormEditorID()) == low) {
                return kw;
            }
        }
        return nullptr;
    }

    void ResolveForms()
    {
        auto* handler = RE::TESDataHandler::GetSingleton();
        if (!handler) {
            return;
        }
        for (auto& c : g_cfg.categories) {
            c.raceIDs.clear();
            for (const auto& entry : c.races) {
                const auto bar = entry.find('|');
                if (bar == std::string::npos) {
                    spdlog::warn("[{}] invalid race entry '{}' (use Plugin.esp|0xFormID)", c.name, entry);
                    continue;
                }
                try {
                    const auto mod = Trim(entry.substr(0, bar));
                    const auto id = static_cast<RE::FormID>(std::stoul(Trim(entry.substr(bar + 1)), nullptr, 16));
                    if (auto* form = handler->LookupForm(id, mod)) {
                        c.raceIDs.push_back(form->GetFormID());
                    } else {
                        spdlog::warn("[{}] race '{}' not found (is the plugin loaded?)", c.name, entry);
                    }
                } catch (...) {
                    spdlog::warn("[{}] invalid race entry '{}'", c.name, entry);
                }
            }

            c.keywordPtrs.clear();
            for (const auto& kwStr : c.keywords) {
                if (auto* kw = ResolveKeywordForm(kwStr)) {
                    c.keywordPtrs.push_back(kw);
                } else {
                    spdlog::warn("[{}] keyword '{}' not found", c.name, kwStr);
                }
            }
        }
    }

    bool HasAnyKeyword(RE::Actor* a_actor, const Category& a_cat)
    {
        const auto* race = a_actor->GetRace();
        for (auto* kw : a_cat.keywordPtrs) {
            if (kw && (a_actor->HasKeyword(kw) || (race && race->HasKeyword(kw)))) {
                return true;
            }
        }
        for (const auto& kwStr : a_cat.keywords) {
            if (a_actor->HasKeywordByEditorID(kwStr) || (race && race->HasKeywordString(kwStr))) {
                return true;
            }
        }
        return false;
    }

    const Category* Classify(RE::Actor* a_actor)
    {
        if (!a_actor) {
            return nullptr;
        }
        const auto*       race = a_actor->GetRace();
        const char*       rawName = a_actor->GetName();
        const std::string name = rawName ? Lower(rawName) : std::string();

        for (const auto& c : g_cfg.categories) {
            if (!c.keywords.empty() && HasAnyKeyword(a_actor, c)) {
                return &c;
            }
            if (race && std::find(c.raceIDs.begin(), c.raceIDs.end(), race->GetFormID()) != c.raceIDs.end()) {
                return &c;
            }
            if (!name.empty() && std::find(c.names.begin(), c.names.end(), name) != c.names.end()) {
                return &c;
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------------------ debug log (summarized)
    struct LogState
    {
        std::chrono::steady_clock::time_point last{};
        int                                   suppressed{ 0 };
    };
    std::unordered_map<std::string, LogState> g_logState;

    void LogHit(const char* a_label, RE::Actor* a_who, const Category* a_cat, float a_before, float a_after)
    {
        const char*       rawName = a_who->GetName();
        const std::string key = std::string(a_label) + "|" + (rawName ? rawName : "");
        const auto        now = std::chrono::steady_clock::now();
        auto&             st = g_logState[key];
        if (st.last.time_since_epoch().count() != 0 && now - st.last < std::chrono::seconds(1)) {
            ++st.suppressed;
            return;
        }
        std::string extra;
        if (st.suppressed > 0) {
            extra = " (+" + std::to_string(st.suppressed) + " similar hits in the last second)";
        }
        st.last = now;
        st.suppressed = 0;

        const auto* race = a_who->GetRace();
        spdlog::info("{} '{}' [{}] race='{}' ({}): damage {:.2f} -> {:.2f}{}",
            a_label, rawName ? rawName : "?", a_cat ? a_cat->name.c_str() : "Default",
            race && race->GetName() ? race->GetName() : "?", RaceKey(race), a_before, a_after, extra);
    }

    // Applies the delta directly to Health because HandleHealthDamage runs AFTER the engine subtracts a_damage.
    void ApplyHealthDelta(RE::Actor* a_target, float a_originalDamage, float a_scaledDamage)
    {
        const float diff = a_scaledDamage - a_originalDamage;
        if (std::fabs(diff) <= 0.001f) {
            return;
        }
        if (auto* avOwner = a_target->AsActorValueOwner()) {
            avOwner->RestoreActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kHealth, diff);
        }
    }

    // ------------------------------------------------------------------ hooks
    struct PlayerDamageHook
    {
        static void Thunk(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage)
        {
            if (g_cfg.enabled && a_this && a_attacker && a_attacker != a_this && std::fabs(a_damage) > 0.001f) {
                const Category* cat = Classify(a_attacker);
                const float     mult = cat ? cat->incoming : g_cfg.defaultIncoming;
                const float     scaled = a_damage * (mult / g_cfg.baseIncoming);
                if (g_cfg.debugLog) {
                    LogHit("hit by", a_attacker, cat, a_damage, scaled);
                }
                ApplyHealthDelta(a_this, a_damage, scaled);
                a_damage = scaled;
            } else if (g_cfg.enabled && g_cfg.debugLog && std::fabs(a_damage) >= 0.05f) {
                spdlog::info("damage with NO attacker ({}): {:.2f} (no category applied)",
                    a_attacker ? "attacker is the player" : "attacker is null", a_damage);
            }
            func(a_this, a_attacker, a_damage);
        }

        static inline REL::Relocation<decltype(Thunk)> func;

        static void Install()
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_PlayerCharacter[0] };
            func = vtbl.write_vfunc(0x104, Thunk);
            spdlog::info("hook installed (PlayerCharacter::HandleHealthDamage)");
        }
    };

    struct NpcDamageHook
    {
        static void Thunk(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage)
        {
            if (g_cfg.enabled && a_this && a_attacker && a_attacker->IsPlayerRef() && a_this != a_attacker && std::fabs(a_damage) > 0.001f) {
                const Category* cat = Classify(a_this);
                if (cat && cat->outgoing >= 0.0f) {
                    const float scaled = a_damage * (cat->outgoing / g_cfg.outgoing);
                    if (g_cfg.debugLog) {
                        LogHit("you hit", a_this, cat, a_damage, scaled);
                    }
                    ApplyHealthDelta(a_this, a_damage, scaled);
                    a_damage = scaled;
                }
            }
            func(a_this, a_attacker, a_damage);
        }

        static inline REL::Relocation<decltype(Thunk)> func;

        static void Install()
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_Character[0] };
            func = vtbl.write_vfunc(0x104, Thunk);
            spdlog::info("hook installed (Character::HandleHealthDamage)");
        }
    };

    // ------------------------------------------------------------------ game settings
    void SetGameSetting(const char* a_name, float a_value, bool a_warnIfChanged)
    {
        auto* collection = RE::GameSettingCollection::GetSingleton();
        auto* setting = collection ? collection->GetSetting(a_name) : nullptr;
        if (!setting) {
            return;
        }
        const float old = setting->GetFloat();
        if (a_warnIfChanged && std::fabs(old - 1.0f) > 0.001f) {
            spdlog::warn("{} was {} before this mod: another mod may also change it", a_name, old);
        }
        setting->data.f = a_value;
    }

    void ApplyGameSettings(bool a_warnIfChanged)
    {
        constexpr const char* kToPC[] = {
            "fDiffMultHPToPCVE", "fDiffMultHPToPCE", "fDiffMultHPToPCN",
            "fDiffMultHPToPCH", "fDiffMultHPToPCVH", "fDiffMultHPToPCL"
        };
        constexpr const char* kByPC[] = {
            "fDiffMultHPByPCVE", "fDiffMultHPByPCE", "fDiffMultHPByPCN",
            "fDiffMultHPByPCH", "fDiffMultHPByPCVH", "fDiffMultHPByPCL"
        };
        for (const char* name : kToPC) {
            SetGameSetting(name, g_cfg.baseIncoming, a_warnIfChanged && std::string(name) == "fDiffMultHPToPCN");
        }
        for (const char* name : kByPC) {
            SetGameSetting(name, g_cfg.outgoing, a_warnIfChanged && std::string(name) == "fDiffMultHPByPCN");
        }
        spdlog::info("difficulty game settings applied: incoming={} outgoing={}", g_cfg.baseIncoming, g_cfg.outgoing);
    }

    // ------------------------------------------------------------------ SKSE Menu Framework page (optional)
    bool g_savedMessage = false;

    void SaveAllToIni()
    {
        UpdateIniValue("General", "fBaseIncomingMult", FormatFloat(g_cfg.baseIncoming));
        UpdateIniValue("General", "fOutgoingMult", FormatFloat(g_cfg.outgoing));
        UpdateIniValue("General", "fDefaultIncomingMult", FormatFloat(g_cfg.defaultIncoming));
        for (const auto& c : g_cfg.categories) {
            const auto section = "Category." + c.name;
            UpdateIniValue(section, "fIncomingMult", FormatFloat(c.incoming));
            if (c.outgoing >= 0.0f) {
                UpdateIniValue(section, "fOutgoingMult", FormatFloat(c.outgoing));
            }
        }
        spdlog::info("settings saved to the .ini from the menu");
    }

    void __stdcall RenderMenu()
    {
        ImGuiMCP::SeparatorText("Global");
        bool changed = false;
        changed |= ImGuiMCP::SliderFloat("Base incoming (all damage)", &g_cfg.baseIncoming, 0.5f, 6.0f, "%.2f");
        changed |= ImGuiMCP::SliderFloat("Your damage (all sources)", &g_cfg.outgoing, 0.1f, 3.0f, "%.2f");
        if (changed) {
            ApplyGameSettings(false);
            g_savedMessage = false;
        }
        if (ImGuiMCP::SliderFloat("Default (no category)", &g_cfg.defaultIncoming, 0.1f, 6.0f, "%.2f")) {
            g_savedMessage = false;
        }

        ImGuiMCP::SeparatorText("Damage you receive, per enemy type (final multiplier)");
        for (auto& c : g_cfg.categories) {
            const std::string label = c.name + " (in)";
            if (ImGuiMCP::SliderFloat(label.c_str(), &c.incoming, 0.1f, 6.0f, "%.2f")) {
                g_savedMessage = false;
            }
        }

        ImGuiMCP::SeparatorText("Damage you deal, per enemy type (final multiplier)");
        for (auto& c : g_cfg.categories) {
            float             eff = c.outgoing >= 0.0f ? c.outgoing : g_cfg.outgoing;
            const std::string label = c.name + " (out)";
            if (ImGuiMCP::SliderFloat(label.c_str(), &eff, 0.1f, 3.0f, "%.2f")) {
                c.outgoing = eff;
                g_savedMessage = false;
            }
        }

        ImGuiMCP::Spacing();
        if (ImGuiMCP::Button("Save to .ini")) {
            SaveAllToIni();
            g_savedMessage = true;
        }
        if (g_savedMessage) {
            ImGuiMCP::SameLine();
            ImGuiMCP::Text("Saved.");
        }
        ImGuiMCP::TextWrapped(
            "Changes apply immediately. Press Save to keep them for the next game start. "
            "Categories whose 'out' value was never changed follow the global 'Your damage' value.");
    }

    void RegisterMenu()
    {
        if (!SKSEMenuFramework::IsInstalled()) {
            spdlog::info("SKSE Menu Framework not installed; menu disabled (use the .ini)");
            return;
        }
        SKSEMenuFramework::SetSection("Souls Combat Balance");
        SKSEMenuFramework::AddSectionItem("Settings", RenderMenu);
        spdlog::info("menu registered");
    }

    void OnMessage(SKSE::MessagingInterface::Message* a_msg)
    {
        if (a_msg->type == SKSE::MessagingInterface::kDataLoaded && g_cfg.enabled) {
            ResolveForms();
            ApplyGameSettings(true);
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
        spdlog::warn("Skyrim VR is not supported by the damage hooks; only the game settings will be applied");
    } else {
        PlayerDamageHook::Install();
        NpcDamageHook::Install();
    }

    RegisterMenu();
    spdlog::info("SoulsCombatBalance loaded");
    return true;
}
