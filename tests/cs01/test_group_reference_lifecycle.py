#!/usr/bin/env python3
"""Exercise the exact #264 GroupReference callbacks with real intrusive-list code.

Only Group/Player and their scalar GUID/type/assertion dependencies are fixtures.
This is not a worldserver build, a live gameplay test, or a proof that native
Group/Player mutation is safe on multiple threads. The sole native-list writer
is the main thread; readers call only the snapshot API while the reference lives.
"""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile

PIN = "c39dd19e951b8d2d53eec9e05a18e68729365729"
HASHES = {
    "src/server/game/Groups/GroupReference.cpp": "37ce506dc2178c47f0d946f321c4c98ae3b2bbe2",
    "src/server/game/Groups/GroupReference.h": "2bc8f799401dbd4973b955502de8719e32776d08",
    "src/server/game/Groups/GroupReferenceSnapshot.h": "cb6161b420abac296fd7a6945af0ef48918d5c18",
    "src/server/game/Groups/GroupRefMgr.h": "3a965d1955ea56c0f74fc8460ec87e0e794b0a57",
    "src/common/Dynamic/LinkedList.h": "a6b8b08c76126de78f0d1f103719750053a88079",
    "src/common/Dynamic/LinkedReference/RefMgr.h": "f7c7631f0090f8c515c8b655deb5cba51c7ddb57",
    "src/common/Dynamic/LinkedReference/Reference.h": "7991a9f326df314ed88a75260427f02480476473",
}
STUBS = {
    "Define.h": """#pragma once
#include <cstddef>
#include <cstdint>
using uint8 = std::uint8_t;
using uint32 = std::uint32_t;
using std::ptrdiff_t;
""",
    "Errors.h": """#pragma once
#include <cassert>
#define ASSERT(x) assert(x)
""",
    "Group.h": """#pragma once
#include "GroupReference.h"
#include "GroupRefMgr.h"
class Group {
    GroupRefMgr members;
public:
    void LinkMember(GroupReference* ref) { members.insertFirst(ref); }
    GroupReference* GetFirstMember() { return members.getFirst(); }
};
""",
    "Player.h": """#pragma once
#include "GroupReference.h"
struct FixtureGuid {
    std::uint64_t value;
    std::uint64_t GetRawValue() const { return value; }
};
class Player {
    FixtureGuid guid;
public:
    explicit Player(std::uint64_t value) : guid{value} {}
    FixtureGuid GetGUID() const { return guid; }
    GroupReference active;
    GroupReference original;
};
""",
}
HARNESS = r'''
#include "Group.h"
#include "Player.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>
#include <vector>

using Guids = std::vector<std::uint64_t>;
std::atomic<unsigned long> checks{0};

void require(bool ok, char const* message)
{
    if (!ok)
    {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(42);
    }
    ++checks;
}

void expect(GroupReference const& ref, Guids expected)
{
    auto const actual = ref.SnapshotConnectedMemberGuids();
    require(actual && *actual == expected, "snapshot differs from expected membership");
}

// Use the actual intrusive list as an independent oracle at quiescent points.
void nativeEquivalent(GroupReference& ref)
{
    Guids expected;
    if (auto* group = ref.getTarget())
        for (auto* member = group->GetFirstMember(); member; member = member->next())
            expected.push_back(member->GetSource()->GetGUID().GetRawValue());
    std::sort(expected.begin(), expected.end());
    expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
    expect(ref, expected);
}

int main()
{
    Group a, b;
    Player subject(10), peerA(20), peerB(30);
    expect(subject.active, {});
    subject.active.link(&a, &subject);
    peerA.active.link(&a, &peerA);
    peerB.active.link(&b, &peerB);
    expect(subject.active, {10, 20});
    nativeEquivalent(subject.active);

    // Native link() on an already linked reference must withdraw the old link.
    subject.active.link(&b, &subject);
    expect(peerA.active, {20});
    expect(subject.active, {10, 30});
    nativeEquivalent(subject.active);
    subject.active.link(&b, &subject);
    expect(subject.active, {10, 30});

    // Reproduce the active/original reference sequence used by Player BG entry
    // and exit, without claiming the full Player methods were executed.
    subject.active.link(&a, &subject);
    subject.original.link(&a, &subject);
    expect(peerA.active, {10, 20});
    subject.active.unlink();
    expect(subject.active, {});
    expect(subject.original, {10, 20});
    subject.active.link(&b, &subject);
    expect(subject.active, {10, 30});
    expect(subject.original, {10, 20});
    nativeEquivalent(subject.original);
    subject.active.unlink();
    subject.active.link(&a, &subject);
    subject.original.unlink();
    expect(subject.active, {10, 20});
    expect(subject.original, {});
    nativeEquivalent(subject.active);

    // Invalid player identity must refuse rather than silently skip a member.
    {
        Player bad(0);
        bad.active.link(&a, &bad);
        require(!subject.active.SnapshotConnectedMemberGuids(), "zero GUID accepted");
    }
    expect(subject.active, {10, 20});

    // Source object destruction uses the real GroupReference destructor.
    alignas(Player) unsigned char playerStorage[sizeof(Player)];
    auto* oldPlayer = new (playerStorage) Player(40);
    oldPlayer->active.link(&a, oldPlayer);
    expect(subject.active, {10, 20, 40});
    oldPlayer->~Player();
    expect(subject.active, {10, 20});
    auto* newPlayer = new (playerStorage) Player(50);
    expect(newPlayer->active, {});
    newPlayer->active.link(&a, newPlayer);
    expect(subject.active, {10, 20, 50});
    newPlayer->~Player();
    expect(subject.active, {10, 20});

    // Target destruction uses the actual RefMgr destructor and invalidate().
    alignas(Group) unsigned char groupStorage[sizeof(Group)];
    auto* oldGroup = new (groupStorage) Group;
    subject.active.link(oldGroup, &subject);
    subject.original.link(oldGroup, &subject);
    expect(subject.active, {10});
    oldGroup->~Group();
    require(!subject.active.getTarget() && !subject.original.getTarget(),
        "target destruction did not invalidate both references");
    expect(subject.active, {});
    expect(subject.original, {});
    auto* newGroup = new (groupStorage) Group;
    subject.active.link(newGroup, &subject);
    expect(subject.active, {10});
    expect(subject.original, {});
    nativeEquivalent(subject.active);
    newGroup->~Group();
    expect(subject.active, {});

    // Snapshot readers never walk the intrusive list or access Player/Group
    // fields. Native mutation stays on one owner thread; all objects outlive
    // the readers. An empty result is allowed during unlink/relink.
    subject.active.link(&a, &subject);
    std::atomic<bool> stop{false};
    std::atomic<unsigned> ready{0};
    std::thread readers[4];
    Guids const left{10, 20}, right{10, 30};
    for (auto& reader : readers)
        reader = std::thread([&] {
            auto check = [&] {
                auto const result = subject.active.SnapshotConnectedMemberGuids();
                require(result && (result->empty() || *result == left || *result == right),
                    "mixed or invalid concurrent snapshot");
            };
            check();
            ++ready;
            while (!stop.load())
                check();
        });
    while (ready.load() != 4)
        std::this_thread::yield();
    for (unsigned i = 0; i != 10000; ++i)
    {
        subject.active.link(&b, &subject);
        expect(subject.active, right);
        subject.active.link(&a, &subject);
        expect(subject.active, left);
    }
    stop.store(true);
    for (auto& reader : readers)
        reader.join();
    nativeEquivalent(subject.active);
    subject.active.unlink();
    subject.active.unlink();
    expect(subject.active, {});
    expect(peerA.active, {20});
    expect(peerB.active, {30});
    std::cout << checks.load() << " lifecycle checks passed\n";
}
'''

def verify(root):
    for name, expected in HASHES.items():
        data = (root / name).read_bytes()
        actual = hashlib.sha1(f"blob {len(data)}\0".encode() + data).hexdigest()
        if actual != expected:
            raise SystemExit(f"Source pin mismatch: {name}: {actual} != {expected}")
    print(f"Verified all {len(HASHES)} source blobs from {PIN}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--cxx", default="g++")
    parser.add_argument("--std", choices=("c++17", "c++20"), default="c++17")
    parser.add_argument("--mutants", action="store_true")
    args = parser.parse_args()
    root = args.root.resolve()
    verify(root)
    groups = root / "src/server/game/Groups"
    common = root / "src/common"
    original = (groups / "GroupReference.cpp").read_text()
    with tempfile.TemporaryDirectory(prefix="cs01-group-lifecycle-") as directory:
        work = Path(directory)
        for name, content in STUBS.items():
            (work / name).write_text(content)
        (work / "test.cpp").write_text(HARNESS)
        native = work / "GroupReference.cpp"
        executable = work / "test"
        command = [
            args.cxx, "-std=" + args.std, "-O1", "-Wall", "-Wextra", "-Werror",
            "-pedantic", "-pthread", "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(work), "-I", str(groups), "-I", str(common),
            "-I", str(common / "Dynamic"), "-I", str(common / "Dynamic/LinkedReference"),
            str(native), str(work / "test.cpp"), "-o", str(executable),
        ]

        def run(label, source, expected):
            native.write_text(source)
            subprocess.run(command, check=True, cwd=work, timeout=120)
            result = subprocess.run([str(executable)], capture_output=True, text=True,
                                    cwd=work, timeout=60)
            print(f"{label}: exit={result.returncode} {result.stdout}{result.stderr}", flush=True)
            if result.returncode != expected or (expected == 42 and "FAIL:" not in result.stderr):
                raise SystemExit(f"Unexpected result for {label}")

        run("exact native callbacks", original, 0)
        if args.mutants:
            mutations = {
                "missing publish": (
                    "ConnectedMembership().Publish(this, getTarget(), GetSource()->GetGUID().GetRawValue());",
                    "(void)0;"),
                "missing source unlink": (
                    "// called from unlink(), including already-unlinked references\n    ConnectedMembership().Withdraw(this);",
                    "// called from unlink(), including already-unlinked references\n    (void)0;"),
                "missing target invalidation": (
                    "// called from invalidate() while the target identity is still valid\n    ConnectedMembership().Withdraw(this);",
                    "// called from invalidate() while the target identity is still valid\n    (void)0;"),
            }
            for label, (before, after) in mutations.items():
                if original.count(before) != 1:
                    raise SystemExit(f"Mutation anchor mismatch: {label}")
                run(label, original.replace(before, after, 1), 42)


if __name__ == "__main__":
    main()
