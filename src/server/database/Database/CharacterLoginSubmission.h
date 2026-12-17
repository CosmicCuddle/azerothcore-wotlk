/*
 * CosmicCuddle — one-shot process-local login delivery binding.
 * Not a durable lease or general database holder submission lock.
 * All methods run on the existing session/callback owning context.
 */
#pragma once
#include <memory>
#include <optional>
#include <utility>

namespace Acore::CharacterWriteOrdering
{
    enum class LoginReadMode { Legacy, ExperimentalSnapshot };

    class LoginSubmissionOwner;
    class LoginSubmission
    {
        friend class LoginSubmissionOwner;
        struct Token { LoginReadMode mode; };
        std::shared_ptr<Token const> _token;
    public:
        LoginSubmission() = default;
        LoginSubmission(LoginSubmission const&) = delete;
        LoginSubmission& operator=(LoginSubmission const&) = delete;
        bool IsBound() const { return bool(_token); }
    };

    // Token identity is independent of the WorldSession address and
    // account ID. Holder retains its token even after cancellation, so
    // neither pointer reuse nor reload can make it a fresh request.
    class LoginSubmissionOwner
    {
        std::shared_ptr<LoginSubmission::Token const> _pending;
    public:
        LoginSubmissionOwner() = default;
        LoginSubmissionOwner(LoginSubmissionOwner const&) = delete;
        LoginSubmissionOwner& operator=(LoginSubmissionOwner const&) = delete;

        bool Begin(LoginSubmission& submission, LoginReadMode mode)
        {
            if (_pending || submission._token)
                return false;
            auto token = std::make_shared<LoginSubmission::Token const>(LoginSubmission::Token{mode});
            _pending = token;
            submission._token = std::move(token);
            return true;
        }

        std::optional<LoginReadMode> Consume(LoginSubmission const& submission)
        {
            if (!_pending || _pending != submission._token)
                return std::nullopt;
            auto mode = _pending->mode;
            _pending.reset();
            return mode;
        }

        bool HasPending() const { return bool(_pending); }

        // Prevent delivery only. SQL task may still be running; a future
        // durable adapter must drain it before releasing ownership.
        bool Cancel()
        {
            if (!_pending)
                return false;
            _pending.reset();
            return true;
        }
    };
}
