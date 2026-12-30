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
//
// How it works (made for the Adept / normal difficulty):
//  1) Changing the damage argument of HandleHealthDamage has no effect, so the game always takes the RAW
//     hit (with fDiffMultHPToPCN). A give-back after the hit comes too late when the raw hit already took
//     health to 0, and a give-back before the hit is capped at max health. So the mod NEVER gives damage back:
//     the game's difficulty settings are set to the SMALLEST multiplier in use, and the
//     hooks only ADD the missing extra damage on top:
//       fDiffMultHPToPCN = min(BaseIncoming, DefaultIncoming, every category fIncomingMult)
//       fDiffMultHPByPCN = min(OutgoingMult, every category fOutgoingMult)
//  2) hook on the player -> extra = rawDamage * (wanted / gameSetting - 1), always >= 0
//       hit with an attacker   : wanted = category fIncomingMult (or fDefaultIncomingMult)
//       hit with no attacker   : wanted = fBaseIncomingMult (traps, falls, environment)
//     hook on NPCs -> damage the PLAYER deals: wanted = category fOutgoingMult (or the global fOutgoingMult)
//     Because the raw hit is never bigger than the final hit, a hit that should not kill never kills.
//  3) Enemies are matched to categories by keywords, actor names or races (first match wins).
//  4) Optional in-game menu (SKSE Menu Framework): edit every value live and see the last attacker.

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
#include <mutex>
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
        std::string              name;
        std::vector<std::string> keywords;  // actor keywords (editor IDs)
        std::vector<std::string> names;     // actor names, lowercase, exact match
        std::vector<std::string> races;     // "Plugin.esp|0xFormID" of a race
        std::vector<RE::FormID>  raceIDs;   // races resolved at data load
        float                    incoming{ 1.0f };   // final multiplier for damage the player receives
        float                    outgoing{ -1.0f };  // final multiplier for damage the player deals (<0 = use global)
    };

    struct Config
    {
        bool  enabled = true;
        bool  debugLog = false;
        float baseIncoming = 1.0f;      // damage with no attacker (traps, falls, environment)
        float outgoing = 1.0f;          // damage the player deals (categories with no fOutgoingMult)
        float defaultIncoming = 2.0f;   // attackers that match no category
        std::vector<Category> categories;
    };

    Config g_cfg;

    // Values actually written to the game settings (the smallest multiplier in use, see the header).
    float g_gameIncoming = 1.0f;
    float g_gameOutgoing = 1.0f;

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
        s.erase(0, s.find_first_not_of(ws));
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
        auto add = [](const char* name, std::vector<std::string> kw, std::vector<std::string> names, float mult) {
            Category c;
            c.name = name;
            c.keywords = std::move(kw);
            c.names = std::move(names);
            c.incoming = mult;
            g_cfg.categories.push_back(std::move(c));
        };
        add("Dragon", { "ActorTypeDragon" }, {}, 2.0f);
        add("Large", { "ActorTypeGiant", "ActorTypeTroll" }, {}, 2.25f);
        add("Werebeasts", {}, { "werewolf", "werebear" }, 2.25f);
        add("LargeBeasts", {}, { "bear", "cave bear", "snow bear", "sabre cat", "snowy sabre cat" }, 1.75f);
        add("Spriggans", {}, { "spriggan", "spriggan matron", "spriggan earth mother", "burnt spriggan" }, 2.0f);
        add("DaedraAndAutomata", { "ActorTypeDaedra", "ActorTypeDwarven" }, {}, 2.5f);
        add("Humanoid", { "ActorTypeNPC", "ActorTypeUndead" }, {}, 2.75f);
        add("Animal", { "ActorTypeAnimal" }, {}, 1.5f);
    }

    // Creates the .ini on first run.
    void WriteDefaultIni()
    {
        std::filesystem::create_directories(std::filesystem::path(kIniPath).parent_path());
        std::ofstream out(kIniPath, std::ios::trunc);
        out << "; SoulsCombatBalance - settings (auto-generated on first run)\n"
               "; Made for the normal difficulty (Adept). Other difficulties add their own multipliers on top.\n"
               "; You can also change the main values in-game with the SKSE Menu Framework (optional mod).\n"
               "\n"
               "[General]\n"
               "bEnableMod=1\n"
               "; 1 = writes hits (attacker, race, category, damage) to SoulsCombatBalance.log, to help tuning.\n"
               "; Repeated hits from the same attacker are summarized (one line per second).\n"
               "bEnableDebugLog=0\n"
               "\n"
               "; Damage the player RECEIVES with NO attacker (traps, falls, environment).\n"
               "; Attacks that have an attacker (weapons, arrows, spells, dragon breath) use the categories below.\n"
               "; (The game setting fDiffMultHPToPCN is set to the smallest of all values; the mod adds the rest.)\n"
               "fBaseIncomingMult=1.0\n"
               "; Damage the player DEALS (including spells) to enemies whose category has no fOutgoingMult.\n"
               "fOutgoingMult=1.0\n"
               "; Final multiplier for attackers that match no category below\n"
               "fDefaultIncomingMult=2.0\n"
               "\n"
               "; Categories are checked from top to bottom; the first one that matches wins.\n"
               "; A category matches an actor if ANY of these is true:\n"
               ";   Keywords = comma separated actor keywords (the creature's race or base keywords)\n"
               ";   Names    = comma separated actor names, exactly as shown in the log (case does not matter)\n"
               ";   Races    = comma separated races as Plugin.esp|0xFormID (the log prints the race like this)\n"
               "; fIncomingMult = FINAL multiplier for everything that attacker does to you\n"
               ";   (weapons, claws, bites, arrows, spells, dragon breath).\n"
               "; fOutgoingMult (optional) = FINAL multiplier for the damage YOU deal to that type of enemy.\n"
               ";   If omitted, the global fOutgoingMult above is used.\n"
               "; You can add more [Category.Name] sections or reorder them.\n";
        for (const auto& c : g_cfg.categories) {
            out << "\n[Category." << c.name << "]\n";
            if (!c.keywords.empty()) out << "Keywords=" << JoinList(c.keywords) << "\n";
            if (!c.names.empty()) out << "Names=" << JoinList(c.names) << "\n";
            if (!c.races.empty()) out << "Races=" << JoinList(c.races) << "\n";
            out << "fIncomingMult=" << FormatFloat(c.incoming) << "\n";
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

    // Updates (or adds) "key=value" inside [section], keeping every other line (and comment) of the file.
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
        std::size_t lastInSection = 0;  // index of the last non-empty line of the target section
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

    // Resolves the "Plugin.esp|0xFormID" race entries once the game data is loaded.
    void ResolveRaces()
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
        }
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

    // Returns the first matching category, or nullptr (= default).
    const Category* Classify(RE::Actor* a_actor)
    {
        if (!a_actor) {
            return nullptr;
        }
        const auto* race = a_actor->GetRace();
        const char* rawName = a_actor->GetName();
        const std::string name = rawName ? Lower(rawName) : std::string();

        for (const auto& c : g_cfg.categories) {
            if (!c.keywords.empty() && HasAnyKeyword(a_actor, c.keywords)) {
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

    // ------------------------------------------------------------------ debug log + "last hit" panel
    struct LastHit
    {
        bool        valid{ false };
        std::string who;
        std::string category;
        std::string race;
        float       gameDamage{ 0.0f };
        float       wantedRatio{ 1.0f };
        float       extra{ 0.0f };
    };
    std::mutex g_lastMutex;
    LastHit    g_lastIncoming;  // last hit the player received
    LastHit    g_lastOutgoing;  // last hit the player dealt

    struct LogState
    {
        std::chrono::steady_clock::time_point last{};
        int                                   suppressed{ 0 };
    };
    std::unordered_map<std::string, LogState> g_logState;

    // At most one log line per second for the same attacker; the rest is counted.
    bool RateLimitOk(const std::string& a_key, std::string& a_extra)
    {
        const auto now = std::chrono::steady_clock::now();
        auto&      st = g_logState[a_key];
        if (st.last.time_since_epoch().count() != 0 && now - st.last < std::chrono::seconds(1)) {
            ++st.suppressed;
            return false;
        }
        if (st.suppressed > 0) {
            a_extra = " (+" + std::to_string(st.suppressed) + " similar hits in the last second)";
        }
        st.last = now;
        st.suppressed = 0;
        return true;
    }

    void RecordHit(const char* a_label, LastHit& a_slot, RE::Actor* a_who, const Category* a_cat,
        float a_damage, float a_ratio, float a_extra)
    {
        const char* rawName = a_who->GetName();
        const auto* race = a_who->GetRace();
        {
            std::lock_guard<std::mutex> lock(g_lastMutex);
            a_slot.valid = true;
            a_slot.who = rawName ? rawName : "?";
            a_slot.category = a_cat ? a_cat->name : "Default";
            a_slot.race = RaceKey(race);
            a_slot.gameDamage = a_damage;
            a_slot.wantedRatio = a_ratio;
            a_slot.extra = a_extra;
        }
        if (!g_cfg.debugLog) {
            return;
        }
        std::string extra;
        if (!RateLimitOk(std::string(a_label) + "|" + (rawName ? rawName : ""), extra)) {
            return;
        }
        spdlog::info("{} '{}' [{}] race='{}' ({}): game damage {:.2f}, wanted x{:.3f}, extra {:.2f}{}",
            a_label, rawName ? rawName : "?", a_cat ? a_cat->name.c_str() : "Default",
            race && race->GetName() ? race->GetName() : "?", RaceKey(race), a_damage, a_ratio, a_extra, extra);
    }

    // True while the mod itself is dealing the extra damage. DamageActorValue can call HandleHealthDamage
    // again (with no attacker); without this guard the extra damage would be treated as a new hit and
    // generate more extra damage, over and over, until the player dies.
    thread_local bool t_dealingExtra = false;

    struct ExtraDamageGuard
    {
        ExtraDamageGuard() { t_dealingExtra = true; }
        ~ExtraDamageGuard() { t_dealingExtra = false; }
        ExtraDamageGuard(const ExtraDamageGuard&) = delete;
        ExtraDamageGuard& operator=(const ExtraDamageGuard&) = delete;
    };

    // The game applies the health loss by itself: changing the damage passed to HandleHealthDamage has no
    // effect on the real health (confirmed with the debug log). So the hooks let the original run untouched
    // and then deal the EXTRA damage directly on the actor's health. a_extra is always >= 0: the game
    // settings hold the smallest multiplier, so nothing is ever given back (a give-back can come too late
    // when the raw hit takes health to 0, and is capped at max health).
    void QueueExtraDamage(RE::ActorHandle a_handle, float a_extra)
    {
        auto* tasks = SKSE::GetTaskInterface();
        if (!tasks || a_extra <= 0.0f) {
            return;
        }
        // runs on the game's main thread, after the current hit was processed
        tasks->AddTask([a_handle, a_extra]() {
            auto actor = a_handle.get();
            if (!actor || actor->IsDead()) {
                return;
            }
            auto* avo = actor->AsActorValueOwner();
            if (avo->GetActorValue(RE::ActorValue::kHealth) <= 0.0f) {
                return;
            }
            const ExtraDamageGuard guard;  // the hooks ignore this damage
            avo->DamageActorValue(RE::ActorValue::kHealth, a_extra);
        });
    }

    // Hook 1: PlayerCharacter::HandleHealthDamage(attacker, damage) -> damage the player RECEIVES
    struct PlayerDamageHook
    {
        static void Thunk(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage)
        {
            if (t_dealingExtra || !g_cfg.enabled || !a_this || a_damage >= 0.0f) {
                func(a_this, a_attacker, a_damage);  // a_damage is negative when health is lost
                return;
            }

            func(a_this, a_attacker, a_damage);  // the original always gets the original damage

            // a_damage was dealt with the game setting (g_gameIncoming, the smallest multiplier):
            // only extra damage is ever needed to reach the wanted multiplier.
            const bool  hasAttacker = a_attacker && a_attacker != a_this;
            const Category* cat = hasAttacker ? Classify(a_attacker) : nullptr;
            const float wanted = hasAttacker ? (cat ? cat->incoming : g_cfg.defaultIncoming) : g_cfg.baseIncoming;
            const float ratio = wanted / g_gameIncoming;
            const float extra = (std::max)(0.0f, -a_damage * (ratio - 1.0f));

            if (hasAttacker) {
                RecordHit("hit by", g_lastIncoming, a_attacker, cat, a_damage, ratio, extra);
            } else if (g_cfg.debugLog && std::fabs(a_damage) >= 0.05f) {
                spdlog::info("damage with NO attacker ({}): {:.2f}, wanted x{:.3f}, extra {:.2f}",
                    a_attacker ? "attacker is the player" : "attacker is null", a_damage, ratio, extra);
            }
            if (extra >= 0.01f) {
                QueueExtraDamage(a_this->GetHandle(), extra);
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

    // Hook 2: Character::HandleHealthDamage(attacker, damage) -> damage the player DEALS, per target type
    struct NpcDamageHook
    {
        static void Thunk(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage)
        {
            func(a_this, a_attacker, a_damage);

            if (t_dealingExtra || !g_cfg.enabled || !a_this || !a_attacker || a_damage >= 0.0f) {
                return;
            }
            if (!a_attacker->IsPlayerRef() || a_this == a_attacker) {
                return;
            }
            const Category* cat = Classify(a_this);
            const bool      perType = cat && cat->outgoing >= 0.0f;
            const float     wanted = perType ? cat->outgoing : g_cfg.outgoing;
            const float     ratio = wanted / g_gameOutgoing;  // >= 1: the game setting holds the smallest value
            const float     extra = (std::max)(0.0f, -a_damage * (ratio - 1.0f));
            if (perType || extra >= 0.01f) {
                RecordHit("you hit", g_lastOutgoing, a_this, cat, a_damage, ratio, extra);
            }
            if (extra >= 0.01f) {
                QueueExtraDamage(a_this->GetHandle(), extra);
            }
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
            spdlog::warn("game setting {} not found", a_name);
            return;
        }
        const float old = setting->GetFloat();
        if (std::fabs(old - a_value) < 0.0001f) {
            return;  // unchanged (the menu calls this every frame while a slider moves)
        }
        if (a_warnIfChanged && std::fabs(old - 1.0f) > 0.001f) {
            spdlog::warn("{} was {} before this mod (vanilla Adept is 1.0): another mod may also change it", a_name, old);
        }
        setting->data.f = a_value;
        spdlog::info("{}: {} -> {}", a_name, old, a_value);
    }

    // The game settings get the SMALLEST multiplier in use, so the hooks only ever add damage.
    void ApplyGameSettings(bool a_warnIfChanged)
    {
        float in = (std::min)(g_cfg.baseIncoming, g_cfg.defaultIncoming);
        float out = g_cfg.outgoing;
        for (const auto& c : g_cfg.categories) {
            in = (std::min)(in, c.incoming);
            if (c.outgoing >= 0.0f) {
                out = (std::min)(out, c.outgoing);
            }
        }
        g_gameIncoming = (std::max)(in, 0.01f);
        g_gameOutgoing = (std::max)(out, 0.01f);
        SetGameSetting("fDiffMultHPToPCN", g_gameIncoming, a_warnIfChanged);
        SetGameSetting("fDiffMultHPByPCN", g_gameOutgoing, a_warnIfChanged);
    }

    // ------------------------------------------------------------------ SKSE Menu Framework page (optional)
    bool g_savedMessage = false;

    void SaveAllToIni()
    {
        UpdateIniValue("General", "fBaseIncomingMult", FormatFloat(g_cfg.baseIncoming));
        UpdateIniValue("General", "fOutgoingMult", FormatFloat(g_cfg.outgoing));
        UpdateIniValue("General", "fDefaultIncomingMult", FormatFloat(g_cfg.defaultIncoming));
        UpdateIniValue("General", "bEnableDebugLog", g_cfg.debugLog ? "1" : "0");
        for (const auto& c : g_cfg.categories) {
            const auto section = "Category." + c.name;
            UpdateIniValue(section, "fIncomingMult", FormatFloat(c.incoming));
            if (c.outgoing >= 0.0f) {
                UpdateIniValue(section, "fOutgoingMult", FormatFloat(c.outgoing));
            }
        }
        spdlog::info("settings saved to the .ini from the menu");
    }

    void DrawLastHit(const char* a_title, LastHit& a_slot)
    {
        LastHit h;
        {
            std::lock_guard<std::mutex> lock(g_lastMutex);
            h = a_slot;
        }
        ImGuiMCP::Text("%s", a_title);
        if (!h.valid) {
            ImGuiMCP::Text("   (none yet)");
            return;
        }
        ImGuiMCP::Text("   %s  [%s]", h.who.c_str(), h.category.c_str());
        ImGuiMCP::Text("   race: %s", h.race.c_str());
        ImGuiMCP::Text("   game damage %.2f | wanted x%.3f | extra %.2f", h.gameDamage, h.wantedRatio, h.extra);
    }

    void __stdcall RenderMenu()
    {
        ImGuiMCP::SeparatorText("Last hits (to see which category an enemy falls into)");
        DrawLastHit("Last hit you received:", g_lastIncoming);
        DrawLastHit("Last hit you dealt (only shown for categories with an 'out' value):", g_lastOutgoing);
        ImGuiMCP::Checkbox("Write hits to the log file", &g_cfg.debugLog);

        ImGuiMCP::SeparatorText("Global");
        bool changed = false;
        changed |= ImGuiMCP::SliderFloat("No attacker (traps, falls)", &g_cfg.baseIncoming, 0.5f, 6.0f, "%.2f");
        changed |= ImGuiMCP::SliderFloat("Your damage (default)", &g_cfg.outgoing, 0.1f, 3.0f, "%.2f");
        changed |= ImGuiMCP::SliderFloat("Default (no category)", &g_cfg.defaultIncoming, 0.1f, 6.0f, "%.2f");

        ImGuiMCP::SeparatorText("Damage you receive, per enemy type (final multiplier)");
        for (auto& c : g_cfg.categories) {
            const std::string label = c.name + " (in)";
            changed |= ImGuiMCP::SliderFloat(label.c_str(), &c.incoming, 0.1f, 6.0f, "%.2f");
        }

        ImGuiMCP::SeparatorText("Damage you deal, per enemy type (final multiplier)");
        for (auto& c : g_cfg.categories) {
            float             eff = c.outgoing >= 0.0f ? c.outgoing : g_cfg.outgoing;
            const std::string label = c.name + " (out)";
            if (ImGuiMCP::SliderFloat(label.c_str(), &eff, 0.1f, 3.0f, "%.2f")) {
                c.outgoing = eff;
                changed = true;
            }
        }
        if (changed) {
            ApplyGameSettings(false);  // the game settings follow the smallest value
            g_savedMessage = false;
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
            ResolveRaces();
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
