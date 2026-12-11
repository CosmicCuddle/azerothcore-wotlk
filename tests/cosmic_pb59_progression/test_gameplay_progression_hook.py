#!/usr/bin/env python3
"""Standalone proof of the Core progression dispatch and hook registration."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPTING = ROOT / "src/server/game/Scripting"


def block(source, signature):
    start = source.index(signature)
    indent = source[source.rfind("\n", 0, start) + 1:start]
    return source[start:source.index(f"\n{indent}}}", start) + len(indent) + 2]


def program():
    script = (SCRIPTING / "ScriptDefines/PlayerScript.h").read_text(encoding="utf-8")
    source = (SCRIPTING / "ScriptDefines/PlayerScript.cpp").read_text(encoding="utf-8")
    manager = (SCRIPTING / "ScriptMgr.h").read_text(encoding="utf-8")
    api = re.search(r"(?m)^#define COSMIC_PB59_AUTOGEAR_PROGRESSION_API .*$", manager).group()
    callback = block(script, "virtual bool OnPlayerPB59AutoGearProgression(")
    dispatch = re.search(r"(?m)^ +\[\[nodiscard\]\] bool TryReadPB59AutoGearProgression.*;", manager).group()
    constructor = block(source, "PlayerScript::PlayerScript(")
    hook = block(source, "bool ScriptMgr::TryReadPB59AutoGearProgression(")
    registry = "\n".join(block(manager, signature) for signature in (
        "static void InitEnabledHooksIfNeeded(", "static void AddScript(TScript* const script,",
        "static void Unload()",
    ))
    return r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <utility>
#include <vector>

using uint8 = std::uint8_t;
using uint16 = std::uint16_t;
#define ASSERT(value) assert(value)
""" + api + "\n" + block(script, "enum PlayerHook") + r""";

struct Player {};
struct ScriptObject
{
    explicit ScriptObject(char const*, uint16 totalHooks) : count(totalHooks) {}
    virtual ~ScriptObject() = default;
    uint16 GetTotalAvailableHooks() const { return count; }
    bool isAfterLoadScript() const { return false; }
    void checkValidity() const {}
    uint16 count;
};
struct PlayerScript : ScriptObject
{
    PlayerScript(char const* name, std::vector<uint16> enabledHooks = {});
""" + callback + r"""
};
struct ScriptMgr
{
    void IncreaseScriptCount() {}
""" + dispatch + r"""
};
ScriptMgr manager;
ScriptMgr* sScriptMgr = &manager;
template <typename TScript>
struct ScriptRegistry
{
    static inline std::vector<std::vector<TScript*>> EnabledHooks;
    static inline std::vector<std::pair<TScript*, std::vector<uint16>>> ALScripts;
    static inline std::unordered_map<unsigned, TScript*> ScriptPointerList;
    static inline unsigned _scriptIdCounter = 0;
    static bool _checkMemory(TScript* const) { return true; }
""" + registry + r"""
};
""" + constructor + "\n" + hook + r"""

struct Provider : PlayerScript
{
    Provider(std::vector<uint16> hooks, bool valid, uint8 raw, uint8 effective)
        : PlayerScript("fixture", std::move(hooks)), valid(valid), raw(raw), effective(effective) {}

    bool OnPlayerPB59AutoGearProgression(Player*, uint8& outRaw, uint8& outEffective) override
    {
        ++calls;
        outRaw = raw;
        outEffective = effective;
        return valid;
    }

    bool valid;
    uint8 raw, effective;
    unsigned calls = 0;
};

int main()
{
    static_assert(COSMIC_PB59_AUTOGEAR_PROGRESSION_API == 1);
    static_assert(PLAYERHOOK_ON_PB59_AUTOGEAR_PROGRESSION == PLAYERHOOK_ON_AFTER_TRAIN_SPELL + 1);
    static_assert(PLAYERHOOK_END == PLAYERHOOK_ON_PB59_AUTOGEAR_PROGRESSION + 1);
    using Registry = ScriptRegistry<PlayerScript>;
    Player player;
    unsigned checks = 0, failures = 0;
    auto require = [&](char const* name, bool condition)
    {
        ++checks;
        if (!condition)
        {
            ++failures;
            std::printf("FAIL %s\n", name);
        }
    };
    auto check = [&](char const* name, bool expected, uint8 rawStage = 0, uint8 effectiveStage = 0)
    {
        uint8 raw = 99, effective = 100;
        bool const result = manager.TryReadPB59AutoGearProgression(&player, raw, effective);
        require(name, result == expected && raw == rawStage && effective == effectiveStage);
    };

    check("uninitialized registry", false);
    Registry::InitEnabledHooksIfNeeded(PLAYERHOOK_END);
    check("empty initialized hook", false);
    auto* legacy = new PlayerScript("legacy");
    require("legacy default registration preserves existing hook",
            Registry::EnabledHooks[PLAYERHOOK_ON_SAVE].front() == legacy);
    check("legacy callback declines by default", false);

    auto* excluded = new Provider({PLAYERHOOK_ON_SAVE}, true, 7, 7);
    auto* declined = new Provider({PLAYERHOOK_ON_PB59_AUTOGEAR_PROGRESSION}, false, 255, 255);
    check("no affirmative provider and declined outputs discarded", false);
    require("explicit old hook list does not subscribe to progression", excluded->calls == 0);
    require("explicit progression hook receives query", declined->calls == 1);

    auto* active = new Provider({}, true, 0, 0);
    check("stage zero from a sole provider is available", true);
    active->raw = active->effective = 7;
    check("verified nonzero pair", true, 7, 7);
    unsigned const calls = active->calls;
    uint8 raw = 99, effective = 100;
    bool const result = manager.TryReadPB59AutoGearProgression(nullptr, raw, effective);
    require("null player clears outputs without invoking scripts",
            !result && raw == 0 && effective == 0 && active->calls == calls);

    declined->valid = true;
    declined->raw = declined->effective = 7;
    check("duplicate agreeing providers refuse", false);
    declined->raw = declined->effective = 1;
    check("duplicate disagreeing providers refuse", false);
    declined->valid = false;
    active->raw = 19;
    check("unsupported raw stage clears outputs", false);
    active->raw = 5;
    active->effective = 6;
    check("effective stage above raw clears outputs", false);

    Registry::Unload();
    check("no provider after unload", false);
    std::printf("PB59 gameplay progression hook: %u checks; %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
"""


class GameplayProgressionHookTest(unittest.TestCase):
    def test_exact_dispatch_and_registration(self):
        with tempfile.TemporaryDirectory(prefix="pb59-gameplay-hook-") as folder:
            source = Path(folder) / "progression_hook.cpp"
            source.write_text(program(), encoding="utf-8")
            for flags in (["-O0"], ["-O2", "-DNDEBUG"]):
                with self.subTest(flags=flags):
                    exe = Path(folder) / "progression_hook.exe"
                    cmd = [os.environ.get("CXX", "g++"), "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic",
                           *flags, str(source), "-o", str(exe)]
                    build = subprocess.run(cmd, capture_output=True, text=True)
                    self.assertEqual(build.returncode, 0, build.stderr)
                    result = subprocess.run([str(exe)], capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("15 checks; 0 failures", result.stdout)


if __name__ == "__main__":
    unittest.main()
