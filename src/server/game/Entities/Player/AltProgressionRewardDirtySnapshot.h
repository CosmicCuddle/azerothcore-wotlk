// CosmicCuddle: isolated finite rewarded-row acknowledgement candidate.
// Owner thread only. No Player hook, database writer, or provenance grant.
// Mutation tracking must cover ALL insert/erase/consume paths for the
// selected rows before any native caller may use this contract.
#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>

namespace Acore::AltProgressionRewardDirty
{
    struct Owner
    {
        std::uint32_t guid=0,account=0;
        std::uint64_t epoch=0;
        bool Valid() const {return guid && account && epoch;}
        bool operator==(Owner const& other) const
        {return guid==other.guid && account==other.account && epoch==other.epoch;}
    };

    enum class Mutation { InsertIgnore, Delete };
    enum class SaveOutcome { Unavailable, Busy, PreconditionRejected, Uncertain, VerifiedCommit };

    class Tracker final
    {
        struct Instance final {};
        struct Entry
        {
            std::uint32_t quest=0;
            std::uint64_t version=0;
            Mutation mutation=Mutation::InsertIgnore;
        };

    public:
        class Snapshot final
        {
            friend class Tracker;
            Owner owner;
            std::shared_ptr<Instance const> instance;
            std::array<Entry,2> rows{};
            std::size_t count=0;
            Snapshot()=default;
        public:
            std::size_t Count() const {return count;}
        };

        explicit Tracker(Owner owner) : _owner(owner) {}
        Tracker(Tracker const&)=delete;
        Tracker& operator=(Tracker const&)=delete;
        Tracker(Tracker&&)=delete;
        Tracker& operator=(Tracker&&)=delete;

        // Invoke on EVERY native mutation, including repeated identical
        // values. Never reuse a version when a row was consumed and re-added.
        // Only the future reviewed owner adapter may call this.
        bool Changed(Owner owner,std::uint32_t quest,Mutation mutation)
        {
            if (!Matches(owner) || !quest || _version==std::numeric_limits<std::uint64_t>::max())
                return false;
            _entries.insert_or_assign(quest,Entry{quest,++_version,mutation});
            return true;
        }

        // A legacy save consumes its dirty entry on submission, not a
        // certified durable acknowledgement. Forget it, never infer proof.
        bool ConsumedByLegacySave(Owner owner,std::uint32_t quest)
        {
            return Matches(owner) && quest && _entries.erase(quest)!=0;
        }

        // Observation only: exact current native insertion, not durable
        // evidence. Never use this to reconstruct an earlier save.
        bool HasInsertion(Owner owner,std::uint32_t quest) const
        {
            auto it=_entries.find(quest);
            return Matches(owner) && it!=_entries.end() &&
                it->second.mutation==Mutation::InsertIgnore;
        }

        // Capture only a bounded insertion: one marker, optionally one
        // currently dirty source. Earlier source proof is OUTSIDE this
        // class; absent source/dirty flag is not evidence of persistence.
        std::optional<Snapshot> Capture(Owner owner,std::uint32_t marker,
            std::optional<std::uint32_t> source) const
        {
            if (!Matches(owner) || marker<66001 || marker>66018 ||
                (source && (!*source || *source==marker || (*source>=66001 && *source<=66018))))
                return std::nullopt;
            Snapshot snap;
            snap.owner=owner;
            snap.instance=_instance;
            auto add=[&](std::uint32_t quest)
            {
                auto it=_entries.find(quest);
                if (it==_entries.end() || it->second.mutation!=Mutation::InsertIgnore)
                    return false;
                snap.rows[snap.count++]=it->second;
                return true;
            };
            if (source && !add(*source)) return std::nullopt;
            if (!add(marker)) return std::nullopt;
            return snap;
        }

        // Validate on original attached owner thread before submission.
        // No mutex, callbacks, SQL or world access inside this helper.
        bool Current(Owner owner,Snapshot const& snap) const
        {
            if (!Matches(owner) || !(snap.owner==owner) || snap.instance!=_instance || !snap.count || snap.count>2)
                return false;
            for (std::size_t i=0;i<snap.count;++i)
                if (!Same(snap.rows[i])) return false;
            return true;
        }

        // Only exact verified original transaction may acknowledge.
        // Return individual IDs, not a whole-map clear. The owner adapter
        // must erase matching native entries in the same owner-thread step.
        // Any changed, deleted or independently consumed row is retained.
        struct Acknowledged
        {
            std::array<std::uint32_t,2> quests{};
            std::size_t count=0;
        };
        Acknowledged Acknowledge(Owner owner,Snapshot const& snap,SaveOutcome outcome)
        {
            Acknowledged result;
            if (outcome!=SaveOutcome::VerifiedCommit || !Matches(owner) ||
                !(snap.owner==owner) || snap.instance!=_instance || !snap.count || snap.count>2)
                return result;
            for (std::size_t i=0;i<snap.count;++i)
                if (Same(snap.rows[i]))
                {
                    auto quest=snap.rows[i].quest;
                    _entries.erase(quest);
                    result.quests[result.count++]=quest;
                }
            return result;
        }

        // Release permanently invalidates this instance. Never rebind to
        // a successor owner or reconstruct versions after restart.
        void Detach() { _attached=false; _entries.clear(); }
    private:
        bool Matches(Owner owner) const {return _attached && _owner.Valid() && _owner==owner;}
        bool Same(Entry const& entry) const
        {
            auto it=_entries.find(entry.quest);
            return it!=_entries.end() && it->second.version==entry.version &&
                it->second.mutation==entry.mutation;
        }
        Owner const _owner;
        std::shared_ptr<Instance const> const _instance=std::make_shared<Instance>();
        bool _attached=true;
        std::uint64_t _version=0;
        std::map<std::uint32_t,Entry> _entries;
    };
}
