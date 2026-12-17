/*
 * CosmicCuddle - owner-thread managed character coordinator candidate.
 * Explicit construction only; no global singleton, live activation, or
 * automatic takeover. The caller must establish exclusive writer coverage
 * and drain, not infer them from this process-local coordinator.
 */
#pragma once
#include "ManagedCharacterSaveSql.h"
#include "BoundLoginSnapshot.h"
#include "OrderedCharacterTransactionDispatcher.h"

namespace Acore::CharacterWriteOrdering
{
    class ManagedCharacterCoordinator
    {
    public:
        enum class State { Claim, ClaimProof, Snapshot, SnapshotProof, Ready, Attached,
            SavePreparing, Saving, SaveProof, SaveReady, Closing, Retiring, RetirementProof, Blocked, Retired };
        using Holder=std::shared_ptr<CharacterDatabaseQueryHolder>;

        explicit ManagedCharacterCoordinator(uint64 dispatcherEpoch,std::size_t limit=256)
            : _dispatcher(CharacterDatabase,dispatcherEpoch,limit), _leases(limit), _limit(limit),
              _owner(std::this_thread::get_id()) {}

        ManagedCharacterCoordinator(ManagedCharacterCoordinator const&)=delete;
        ManagedCharacterCoordinator& operator=(ManagedCharacterCoordinator const&)=delete;

        // Supplied holder must already contain the exact complete login
        // catalogue for this key. Caller owns that validation and prior
        // writer drain. No session/Player pointer is retained.
        bool BeginAdmission(DurableClaimKey key,uint64 operation,Holder holder,bool exclusiveDrainVerified)
        {
            if (!OnOwner() || _pumping || !exclusiveDrainVerified || !holder ||
                !ManagedCharacterAdmissionSql::Valid(key) || !operation ||
                _entries.size()>=_limit || _entries.count(key.guid) ||
                holder->GetBufferStatus()!=QueryHolderBufferStatus::NotChecked) return false;
            auto tx=ManagedCharacterAdmissionSql::BuildClaim(key);
            auto guid=key.guid;
            auto [it,inserted]=_entries.try_emplace(guid);
            if (!inserted) return false;
            auto& e=it->second;
            e.key=std::move(key);
            e.holder=std::move(holder);
            auto permit=_dispatcher.TryReserveAdmissionPreparation(guid,operation);
            if (!permit) { _entries.erase(it); return false; }
            e.ticket=permit->ticket;
            e.state=State::Claim;
            // Retain the entry on submission failure; caller must not
            // interpret false as permission to fall back to legacy login.
            if (!_dispatcher.SubmitPrepared(*permit,std::move(tx))) e.state=State::Blocked;
            return true;
        }

        // Nonblocking world-owner pump. No sleep, synchronous database
        // query, arbitrary Player callback, or automatic SQL retry.
        bool Pump()
        {
            if (!OnOwner() || _pumping) return false;
            _pumping=true;
            struct Reset { bool& flag; ~Reset(){flag=false;} } reset{_pumping};
            if (!_dispatcher.Pump()) return false;
            for (auto& [guid,e]:_entries)
            {
                try { Advance(e); }
                catch (...) { e.state=State::Blocked; }
            }
            return true;
        }

        std::optional<State> Status(uint32 guid) const
        {
            auto const* e=Find(guid);
            return e?std::optional<State>(e->state):std::nullopt;
        }

        // Exact snapshot is single-use. The caller must independently
        // verify the session is still the requested owner before creating
        // a Player. No raw session is retained between world ticks.
        Holder TakeReadySnapshot(DurableClaimKey const& key)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Ready || e->snapshotTaken) return {};
            e->snapshotTaken=true;
            return e->holder;
        }

        bool ConfirmAttachment(DurableClaimKey const& key,bool exactPlayerAttached,bool initializationWritersCovered)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Ready || !e->snapshotTaken || !e->snapshotDelivery ||
                !exactPlayerAttached || !initializationWritersCovered) return false;
            if (!_leases.ConfirmPlayerAttached(e->snapshot,true,true) ||
                !_dispatcher.CompleteSnapshotDelivery(*e->snapshotDelivery,true))
            { e->state=State::Blocked; return false; }
            e->snapshotDelivery.reset();
            e->holder.reset();
            e->state=State::Attached;
            return true;
        }

        // Reserve before live capture. A caller with an actual Player
        // uses Player::CaptureManagedMoneySave against the returned fence
        // and these leases. This is NOT a general save or final save.
        std::optional<DurableCharacterFence> BeginMoneySave(DurableClaimKey const& key,uint64 saveId)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Attached || !e->fence || !saveId) return std::nullopt;
            auto id=Identity(*e->fence);
            if (!_leases.MayAdmitOrdinaryWork(id,e->fence->revision)) return std::nullopt;
            auto permit=_dispatcher.TryReservePreparation({key.guid},saveId);
            if (!permit) return std::nullopt;
            e->ticket=permit->ticket;
            e->savePermit=*permit;
            if (!_leases.HoldSave(id,e->fence->revision,saveId,false))
            { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return std::nullopt; }
            e->state=State::SavePreparing;
            return e->fence;
        }

        SessionLeases const& Leases() const { return _leases; }

        bool SubmitMoneySave(ManagedMoneySave save)
        {
            auto* e=FindKey(save.fence.key);
            if (!e || e->state!=State::SavePreparing || !e->fence || !e->savePermit ||
                save.saveId!=e->savePermit->operationId || !SameFence(*e->fence,save.fence) ||
                !ManagedCharacterSaveSql::Valid(save)) return false;
            auto tx=ManagedCharacterSaveSql::Build(save,MutationOutcome::VerifiedCommit);
            e->save=std::move(save);
            auto permit=*e->savePermit;
            e->savePermit.reset();
            if (!_dispatcher.SubmitPrepared(permit,std::move(tx)))
            { e->state=State::Blocked; return false; }
            e->state=State::Saving;
            return true;
        }

        // Only after the owner proves dirty/live state still matches the
        // captured save. No-effect recovery or changed state remains held.
        bool ConfirmMoneySave(DurableClaimKey const& key,bool ownerStateRecovered)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::SaveReady || !ownerStateRecovered ||
                !e->save || !e->saveDelivery) return false;
            auto const& s=*e->save;
            auto next=ManagedCharacterSaveSql::SettledFence(s);
            if (!_leases.ResolveSave({Identity(s.fence),s.fence.revision,s.saveId,next.revision,
                MutationOutcome::VerifiedCommit,true,true,true}) ||
                !_dispatcher.CompleteDelivery(*e->saveDelivery,true))
            { e->state=State::Blocked; return false; }
            e->fence=std::move(next);
            e->save.reset(); e->saveDelivery.reset();
            e->state=State::Attached;
            return true;
        }

        // Deliberately external full/final-save proof, not inferred from
        // the money-only adapter. No current live caller can supply it.
        bool BeginRetirement(DurableClaimKey const& key,uint64 operation,bool finalSaveDrainedAndDetached)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Attached || !e->fence || !operation ||
                !finalSaveDrainedAndDetached) return false;
            auto tx=ManagedCharacterAdmissionSql::BuildRetirement(*e->fence,true);
            auto permit=_dispatcher.TryReservePreparation({key.guid},operation);
            if (!permit) return false;
            e->ticket=permit->ticket;
            if (!_leases.BeginClose(Identity(*e->fence)))
            { _dispatcher.AbandonPreparation(*permit); e->state=State::Blocked; return false; }
            if (!_dispatcher.SubmitPrepared(*permit,std::move(tx)))
            { e->state=State::Blocked; return false; }
            e->state=State::Retiring;
            return true;
        }

        bool ForgetRetired(DurableClaimKey const& key)
        {
            auto* e=FindKey(key);
            if (!e || e->state!=State::Retired) return false;
            return _entries.erase(key.guid)==1;
        }

        bool Drained() const { return OnOwner() && !_pumping && _entries.empty() && _leases.Drained() && _dispatcher.Drained(); }

    private:
        struct Entry
        {
            DurableClaimKey key{};
            State state=State::Blocked;
            Ticket ticket=0;
            Holder holder;
            std::optional<DurableCharacterFence> fence;
            SnapshotIdentity snapshot{};
            BoundLoginSnapshot binding;
            std::optional<SnapshotDelivery> snapshotDelivery;
            bool snapshotTaken=false;
            std::optional<PreparationPermit> savePermit;
            std::optional<ManagedMoneySave> save;
            std::optional<Delivery> saveDelivery;
            std::optional<QueryCallback> proof;
            std::shared_ptr<std::optional<bool>> proofResult;
            std::shared_ptr<std::optional<DurableCharacterFence>> claimResult;
        };

        static SessionIdentity Identity(DurableCharacterFence const& f) { return {f.key.guid,f.key.account,f.epoch}; }
        static bool SameKey(DurableClaimKey const& a,DurableClaimKey const& b)
        { return a.guid==b.guid && a.account==b.account && a.token==b.token; }
        static bool SameFence(DurableCharacterFence const& a,DurableCharacterFence const& b)
        { return SameKey(a.key,b.key) && a.epoch==b.epoch && a.revision==b.revision; }
        bool OnOwner() const { return std::this_thread::get_id()==_owner; }
        Entry const* Find(uint32 guid) const
        {
            if (!OnOwner() || _pumping) return nullptr;
            auto it=_entries.find(guid);
            return it==_entries.end()?nullptr:&it->second;
        }
        Entry* FindKey(DurableClaimKey const& key)
        {
            auto const* e=Find(key.guid);
            return e && SameKey(e->key,key)?const_cast<Entry*>(e):nullptr;
        }

        void StartProof(Entry& e,QueryCallback query,State state)
        {
            e.proofResult=std::make_shared<std::optional<bool>>();
            query.WithCallback([result=e.proofResult](QueryResult row)
            { *result=ManagedCharacterSaveSql::DecodeProof(std::move(row)); });
            e.proof.emplace(std::move(query));
            e.state=state;
        }
        bool PollProof(Entry& e)
        {
            if (!e.proof || !e.proof->InvokeIfReady()) return false;
            e.proof.reset();
            if (!e.proofResult || !e.proofResult->value_or(false))
            { e.state=State::Blocked; return false; }
            return true;
        }

        void Advance(Entry& e)
        {
            auto request=_dispatcher.Recovery(e.ticket);
            using A=ManagedCharacterAdmissionSql;
            using S=ManagedCharacterSaveSql;
            switch (e.state)
            {
                case State::Claim:
                {
                    if (!request) return;
                    e.claimResult=std::make_shared<std::optional<DurableCharacterFence>>();
                    auto result=e.claimResult;
                    if (!_dispatcher.StartPurchaseReadback(*request,PurchasePhaseProof::AdmissionClaimVerified,[key=e.key,result]
                    {
                        auto done=std::make_shared<std::optional<bool>>();
                        auto cb=std::make_shared<QueryCallback>(A::ReadClaim(key));
                        cb->WithCallback([key,result,done](QueryResult row)
                        { *result=A::DecodeClaim(key,std::move(row)); *done=bool(*result); });
                        return [cb,done]() -> std::optional<bool> { cb->InvokeIfReady(); return *done; };
                    })) { e.state=State::Blocked; return; }
                    e.state=State::ClaimProof;
                    return;
                }
                case State::ClaimProof:
                {
                    if (!request || !_dispatcher.HasVerifiedPurchaseReadback(*request,PurchasePhaseProof::AdmissionClaimVerified)) return;
                    if (!e.claimResult || !*e.claimResult) { e.state=State::Blocked; return; }
                    e.fence=**e.claimResult;
                    e.snapshot={Identity(*e.fence),e.fence->revision,e.ticket};
                    if (!_leases.BeginLoad(e.snapshot.owner) ||
                        !_dispatcher.AdvanceAdmissionSnapshot(*request,[&](Ticket ticket)->std::future<void>
                        {
                            if (ticket!=e.snapshot.queryTicket || !e.binding.Authorize(_leases,{e.snapshot,true,true,true},e.holder)) return {};
                            auto cb=CharacterDatabase.DelayQueryHolderSnapshotOnce(e.holder);
                            return std::move(cb.m_future);
                        })) { e.state=State::Blocked; return; }
                    e.state=State::Snapshot;
                    return;
                }
                case State::Snapshot:
                    if (!request) return;
                    if (request->observation!=Observation::SnapshotFutureReady || !e.holder->HasCompletedReadOnlySnapshot())
                    { e.state=State::Blocked; return; }
                    StartProof(e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}) AND NOT EXISTS (SELECT 1 FROM ip_alt_active_operation WHERE buyer_guid={}),1,0)",
                        A::Current(*e.fence),e.key.guid)),State::SnapshotProof);
                    return;
                case State::SnapshotProof:
                    if (!request || !PollProof(e)) return;
                    if (!e.binding.Complete(_leases,*e.holder,true) ||
                        !_dispatcher.AcceptVerifiedSnapshot(*request,SnapshotDisposition::ReadyForOwner,true,true))
                    { e.state=State::Blocked; return; }
                    e.snapshotDelivery=_dispatcher.TakeSnapshotDelivery(e.ticket);
                    e.state=e.snapshotDelivery?State::Ready:State::Blocked;
                    return;
                case State::Saving:
                    if (!request) return;
                    StartProof(e,S::ReadProof(*e.save,MutationOutcome::VerifiedCommit),State::SaveProof);
                    return;
                case State::SaveProof:
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    e.saveDelivery=_dispatcher.TakeDelivery(e.ticket);
                    e.state=e.saveDelivery?State::SaveReady:State::Blocked;
                    return;
                case State::Retiring:
                    if (!request) return;
                    StartProof(e,CharacterDatabase.AsyncQuery(StringFormat("SELECT IF(({}),1,0)",A::Retired(*e.fence))),State::RetirementProof);
                    return;
                case State::RetirementProof:
                {
                    if (!request || !PollProof(e)) return;
                    if (!_dispatcher.AcceptVerifiedOutcome(*request,ReconciledOutcome::VerifiedCommit))
                    { e.state=State::Blocked; return; }
                    auto delivery=_dispatcher.TakeDelivery(e.ticket);
                    if (!delivery || !_leases.Retire({Identity(*e.fence),e.fence->revision,true,true,true,true}) ||
                        !_dispatcher.CompleteDelivery(*delivery,true))
                    { e.state=State::Blocked; return; }
                    e.state=State::Retired;
                    return;
                }
                default: return;
            }
        }

        TransactionDispatcher<decltype(CharacterDatabase)> _dispatcher;
        SessionLeases _leases;
        std::size_t const _limit;
        std::thread::id const _owner;
        std::map<uint32,Entry> _entries;
        bool _pumping=false;
    };
}
