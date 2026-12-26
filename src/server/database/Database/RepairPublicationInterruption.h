// CosmicCuddle - value-only interruption versus publication claim.
// A claim is NOT a SQL submission, acknowledgement, receipt or release.
#pragma once
#include <atomic>
#include <cstdint>
#include <optional>
#include <memory>
#include <utility>

namespace Acore::CharacterWriteOrdering
{
    class RepairPublicationInterruption
    {
        static constexpr unsigned Reservation=1,Effect=2,Interrupted=4;
    public:
        enum class Phase { Reservation, Effect };
        enum class Boundary { BeforeReservationClaim, AfterReservationClaim, AfterEffectClaim };

        RepairPublicationInterruption(std::uint64_t operation,std::uint64_t generation)
            : _operation(operation),_generation(generation) {}
        RepairPublicationInterruption(RepairPublicationInterruption const&)=delete;
        RepairPublicationInterruption& operator=(RepairPublicationInterruption const&)=delete;

        // Intended only at the existing queue publication gate after the
        // exact permit and pool checks. No callback, allocation or SQL here.
        // Failed publication after a claim remains uncertain; never reset.
        [[nodiscard]] bool TryClaim(std::uint64_t operation,std::uint64_t generation,Phase phase)
        {
            if (!Matches(operation,generation)) return false;
            switch (phase)
            {
                case Phase::Reservation:
                {
                    unsigned expected=0;
                    return _state.compare_exchange_strong(expected,Reservation);
                }
                case Phase::Effect:
                {
                    unsigned expected=Reservation;
                    return _state.compare_exchange_strong(expected,Reservation|Effect);
                }
            }
            return false;
        }

        // A producer with an independently obtained, lifetime-safe token
        // may signal before mutation. This does NOT permit mutation, block
        // death, settle a journal or prove absence of competing writers.
        [[nodiscard]] std::optional<Boundary> Interrupt(std::uint64_t operation,std::uint64_t generation)
        {
            if (!Matches(operation,generation)) return std::nullopt;
            auto const prior=_state.fetch_or(Interrupted);
            if (prior&Effect) return Boundary::AfterEffectClaim;
            if (prior&Reservation) return Boundary::AfterReservationClaim;
            return Boundary::BeforeReservationClaim;
        }

    private:
        friend class RepairProducerInterruptionSignal;
        bool Matches(std::uint64_t operation,std::uint64_t generation) const
        {
            return operation && generation && operation==_operation && generation==_generation;
        }
        std::uint64_t const _operation,_generation;
        std::atomic<unsigned> _state{0};
    };

    // Immutable value binding; never retains Player, WorldSession or coordinator.
    class RepairProducerInterruptionSignal
    {
    public:
        RepairProducerInterruptionSignal(std::shared_ptr<RepairPublicationInterruption> token,
            std::uint64_t operation,std::uint64_t generation)
            : _token(std::move(token)),_operation(operation),_generation(generation) {}
        bool Matches(std::uint64_t operation,std::uint64_t generation) const
        {
            return _token && _token->Matches(operation,generation) &&
                operation==_operation && generation==_generation;
        }
        [[nodiscard]] std::optional<RepairPublicationInterruption::Boundary> Interrupt() const
        {
            return Matches(_operation,_generation)?_token->Interrupt(_operation,_generation):std::nullopt;
        }
    private:
        std::shared_ptr<RepairPublicationInterruption> const _token;
        std::uint64_t const _operation,_generation;
    };
}
