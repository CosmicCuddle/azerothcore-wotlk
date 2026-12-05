#!/usr/bin/env bash
# Compile-only fallback for the six exact CS01 development candidates.
# Never installs, starts/stops servers, changes live source/config, or connects to databases.
set -euo pipefail
repos=(azerothcore-wotlk mod-playerbots mod-individual-progression Mod-Naxxramas-Core mod-world-party-scaling mod-character-services)
pins=(e6310e8e63b96fc5db3aaedd074e76c035536ad6 f463701d0bab3c9be2600766c45ed63c03cfe974 b7d1eaf2260b05266b29f7c30e2c5f87e87821d0 5426ea615385989992319b130f21efeddc2a62ee 36ad573c0ee22e24abf3f48b6e40c4bc360ec8e8 f43bc2c98aa7a291b673158fd578be304607b5e1)
paths=(acore acore/modules/mod-playerbots acore/modules/mod-individual-progression acore/modules/mod-naxxramas-core acore/modules/mod-world-party-scaling acore/modules/mod-character-services)
mode=${1:---plan}
if [[ $# -gt 1 || ( "$mode" != --plan && "$mode" != --build ) ]]; then
    echo 'Usage: bash combined-release-build.sh [--plan|--build]' >&2; exit 2
fi
printf '%-30s %s\n' 'Repository' 'Exact revision'
for i in "${!repos[@]}"; do printf '%-30s %s\n' "${repos[i]}" "${pins[i]}"; done
if [[ "$mode" == --plan ]]; then
    echo 'PLAN ONLY: no checkout, build, installation, SQL or server changes.'
    exit 0
fi
# Avoid competing with a running realm. This is not a server control script.
for cmd in git cmake ninja g++ python3 sha256sum df pgrep mktemp tee; do
    command -v "$cmd" >/dev/null || { echo "Missing existing tool: $cmd" >&2; exit 1; }
done
if pgrep -x worldserver >/dev/null || pgrep -x authserver >/dev/null; then
    echo 'Refusing build: a local worldserver or authserver process is running. Use an approved maintenance window or separate development host.' >&2; exit 1
fi
base=${HOME:?HOME is required}
free_kb=$(df -Pk "$base" | awk 'NR==2 {print $4}')
if [[ ! "$free_kb" =~ ^[0-9]+$ ]] || (( free_kb < 25 * 1024 * 1024 )); then
    echo 'Refusing build: at least 25 GiB free in HOME is required for this scratch build.' >&2; exit 1
fi
available_kb=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
if [[ ! "$available_kb" =~ ^[0-9]+$ ]] || (( available_kb < 4 * 1024 * 1024 )); then
    echo 'Refusing build: at least 4 GiB currently available memory required.' >&2; exit 1
fi
root=$(mktemp -d "$base/cs01-release-check.XXXXXXXX")
exec > >(tee "$root/build.log") 2>&1
trap 'rc=$?; echo "Exit status: $rc; scratch evidence retained at $root"' EXIT
printf 'Scratch directory: %s\n' "$root"
cd "$root"
export GIT_TERMINAL_PROMPT=0
for i in "${!repos[@]}"; do
    dir=${paths[i]}
    mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" remote add origin "https://github.com/CosmicCuddle/${repos[i]}.git"
    git -C "$dir" fetch --no-tags --depth=1 origin "${pins[i]}"
    git -C "$dir" checkout --detach FETCH_HEAD
    test "$(git -C "$dir" rev-parse HEAD)" = "${pins[i]}"
    git -C "$dir" log -1 --format='%H %s'
done
for test in test_aqual test_physical_charge test_save_size; do
    g++ -std=c++17 -O1 -Wall -Wextra -Werror -pedantic -fsanitize=undefined -fno-sanitize-recover=all "acore/modules/mod-individual-progression/tests/aqual/$test.cpp" -o "$root/$test"
    "$root/$test"
done
cmake -S acore -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMODULES=static -DSCRIPTS=static \
    -DAPPS_BUILD=world-only -DTOOLS_BUILD=none -DUSE_COREPCH=ON -DUSE_SCRIPTPCH=ON
python3 - <<'PY'
import json
from pathlib import Path
entries=json.loads(Path('build/compile_commands.json').read_text())
for suffix in ('/src/server/game/Spells/Spell.cpp', '/mod-individual-progression/src/vanillaScripts/instance_molten_core.cpp', '/mod-playerbots/src/Bot/Factory/PlayerbotFactory.cpp', '/mod-naxxramas-core/src/Systems/BotRaidConsumables.cpp', '/mod-naxxramas-core/src/Systems/HunterAmmoProvision.cpp'):
    found=[entry for entry in entries if entry['file'].endswith(suffix)]
    assert len(found)==1, (suffix,len(found))
    print('Compile graph:', suffix)
PY
# Single job to limit memory pressure. No installation or server launch.
cmake --build build --target worldserver --parallel 1
binary=build/src/server/apps/worldserver
test -s "$binary" && test -x "$binary"
sha256sum "$binary"
echo 'PASS: candidate Worldserver compiled and linked; gameplay NOT tested.'
