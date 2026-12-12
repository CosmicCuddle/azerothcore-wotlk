/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "Trainer.h"
#include <algorithm>
#include <iostream>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "TrainerCatalogFixture.inc"

struct TrainerCatalogFixture
{
    static void AddTrainer(ObjectMgr& mgr, uint32 id, std::vector<Trainer::Spell> spells)
    {
        mgr._trainers.try_emplace(id, id, Trainer::Type::Tradeskill, 0, "fixture", std::move(spells));
    }

    static void Bind(ObjectMgr& mgr, uint32 creature, uint32 trainer)
    {
        mgr._creatureDefaultTrainers[creature] = trainer;
    }
};

namespace
{
using Catalogue = std::vector<CreatureDefaultTrainerCatalogEntry>;
static_assert(
    std::is_same_v<decltype(std::declval<ObjectMgr const&>().CopyCreatureDefaultTrainerCatalog()), Catalogue>);

unsigned checks = 0;
unsigned failures = 0;

void Check(bool pass, char const* message)
{
    ++checks;
    if (pass)
        return;

    ++failures;
    std::cerr << message << '\n';
}

bool HasBinding(Catalogue const& rows, uint32 creature, uint32 trainer,
                std::optional<std::vector<uint32>> const& spells)
{
    auto const found = std::ranges::find(rows, creature, &CreatureDefaultTrainerCatalogEntry::creatureEntry);
    return found != rows.end() && found->trainerId == trainer && found->spellIds == spells;
}

void TestBindingsAndOwnership()
{
    std::vector<uint32> const sharedSpells{101, 102, 101};
    Catalogue rows;
    {
        ObjectMgr mgr;
        Check(std::as_const(mgr).CopyCreatureDefaultTrainerCatalog().empty(), "Empty binding map should give no rows");
        TrainerCatalogFixture::AddTrainer(mgr, 50, {{.SpellId = 101}, {.SpellId = 102}, {.SpellId = 101}});
        TrainerCatalogFixture::AddTrainer(mgr, 60, {{.SpellId = 201}});
        TrainerCatalogFixture::AddTrainer(mgr, 70, {});
        TrainerCatalogFixture::AddTrainer(mgr, 90, {{.SpellId = 901}});
        Check(std::as_const(mgr).CopyCreatureDefaultTrainerCatalog().empty(),
              "Unbound trainer definitions give no rows");

        TrainerCatalogFixture::Bind(mgr, 1, 50);
        TrainerCatalogFixture::Bind(mgr, 2, 50);
        TrainerCatalogFixture::Bind(mgr, 3, 60);
        TrainerCatalogFixture::Bind(mgr, 4, 70);
        TrainerCatalogFixture::Bind(mgr, 5, 80);
        rows = std::as_const(mgr).CopyCreatureDefaultTrainerCatalog();

        Check(rows.size() == 5, "Expected one row per creature binding, including a dangling binding");
        Check(HasBinding(rows, 1, 50, sharedSpells) && HasBinding(rows, 2, 50, sharedSpells),
              "Shared trainer should preserve each binding and all stored spell IDs in order");
        Check(HasBinding(rows, 3, 60, std::vector<uint32>{201}), "Second trainer must retain its own spell IDs");
        Check(HasBinding(rows, 4, 70, std::vector<uint32>{}),
              "Resolved trainer with no spells must have an empty value");
        Check(HasBinding(rows, 5, 80, std::nullopt), "Dangling trainer must retain its IDs and missing spell value");
        Check(std::ranges::none_of(rows, [](auto const& entry) { return entry.trainerId == 90; }),
              "Unbound trainer must stay absent when other bindings exist");

        auto const copy = std::ranges::find(rows, 1u, &CreatureDefaultTrainerCatalogEntry::creatureEntry);
        if (copy != rows.end())
            copy->spellIds = std::vector<uint32>{999};
        Check(HasBinding(std::as_const(mgr).CopyCreatureDefaultTrainerCatalog(), 1, 50, sharedSpells),
              "Changing an exported row must preserve the original trainer data");
    }
    Check(HasBinding(rows, 1, 50, std::vector<uint32>{999}) && HasBinding(rows, 2, 50, sharedSpells),
          "Independent spell copies must survive destruction of the original stores");
}
} // namespace

int main()
{
    TestBindingsAndOwnership();
    std::cout << checks - failures << '/' << checks << " Core trainer catalog extraction checks passed\n";
    return failures ? 1 : 0;
}
