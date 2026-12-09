#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

// Keys are opaque native reference/group identities, never dereferenced.
// The native reference lifecycle must publish each link and withdraw it on
// both unlink and target invalidation, before the identities can be reused.
class GroupReferenceSnapshot
{
    struct Link
    {
        void const* Group;
        std::uint64_t Guid;
    };
public:
    void Publish(void const* reference, void const* group, std::uint64_t guid)
    {
        std::lock_guard<std::mutex> guard(_mutex);
        if (!reference || !group)
            return;
        _links.insert_or_assign(reference, Link{group, guid});
    }

    void Withdraw(void const* reference)
    {
        std::lock_guard<std::mutex> guard(_mutex);
        _links.erase(reference);
    }

    // Empty means the active reference is unlinked. nullopt means that a
    // linked group contains an invalid identity; do not guess its membership.
    [[nodiscard]] std::optional<std::vector<std::uint64_t>> Capture(void const* activeReference)
    {
        std::lock_guard<std::mutex> guard(_mutex);
        auto const active = _links.find(activeReference);
        std::vector<std::uint64_t> result;
        if (active == _links.end())
            return result;
        for (auto const& entry : _links)
        {
            if (entry.second.Group != active->second.Group)
                continue;
            if (!entry.second.Guid)
                return std::nullopt;
            result.push_back(entry.second.Guid);
        }
        std::sort(result.begin(), result.end());
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }
private:
    std::mutex _mutex;
    std::unordered_map<void const*, Link> _links;
};
