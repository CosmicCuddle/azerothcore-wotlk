#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

// Keys are opaque native reference/group identities, never dereferenced.
// Native callbacks must publish each link and withdraw on unlink/invalidation
// before identities can be reused. The index is not a native lifetime pin.
class GroupReferenceSnapshot
{
    using Members = std::unordered_map<void const*, std::uint64_t>;
public:
    void Publish(void const* reference, void const* group, std::uint64_t guid)
    {
        std::lock_guard<std::mutex> guard(_mutex);
        if (!reference || !group)
            return;
        auto active = _links.find(reference);
        if (active != _links.end() && active->second == group)
        {
            _groups.at(group).at(reference) = guid;
            return;
        }

        // Prepare the new bucket before replacing the existing link. If an
        // allocation fails, leave the old link intact and remove empty buckets.
        auto bucket = _groups.try_emplace(group).first;
        try
        {
            bucket->second.emplace(reference, guid);
            if (active == _links.end())
                _links.emplace(reference, group);
            else
            {
                auto const previous = active->second;
                active->second = group;
                RemoveMember(previous, reference);
            }
        }
        catch (...)
        {
            bucket->second.erase(reference);
            if (bucket->second.empty())
                _groups.erase(bucket);
            throw;
        }
    }

    void Withdraw(void const* reference)
    {
        std::lock_guard<std::mutex> guard(_mutex);
        auto active = _links.find(reference);
        if (active == _links.end())
            return;
        RemoveMember(active->second, reference);
        _links.erase(active);
    }

    // Empty means the active reference is unlinked. nullopt means that a
    // linked group contains an invalid identity; do not guess its membership.
    [[nodiscard]] std::optional<std::vector<std::uint64_t>> Capture(void const* activeReference)
    {
        std::vector<std::uint64_t> result;
        {
            std::lock_guard<std::mutex> guard(_mutex);
            auto const active = _links.find(activeReference);
            if (active == _links.end())
                return result;
            auto const bucket = _groups.find(active->second);
            if (bucket == _groups.end() || !bucket->second.count(activeReference))
                return std::nullopt;
            result.reserve(bucket->second.size());
            for (auto const& member : bucket->second)
            {
                if (!member.second)
                    return std::nullopt;
                result.push_back(member.second);
            }
        }
        // Sorting only copied values does not require the index mutex.
        std::sort(result.begin(), result.end());
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }
private:
    void RemoveMember(void const* group, void const* reference)
    {
        auto bucket = _groups.find(group);
        if (bucket == _groups.end())
            return;
        bucket->second.erase(reference);
        if (bucket->second.empty())
            _groups.erase(bucket);
    }

    std::mutex _mutex;
    std::unordered_map<void const*, void const*> _links;
    std::unordered_map<void const*, Members> _groups;
};
