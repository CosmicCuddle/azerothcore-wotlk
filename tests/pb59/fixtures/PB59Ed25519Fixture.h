#pragma once

#include "PB59SignedRecoveryEvidence.h"

namespace PB59::Custody::RecoveryProof::Test
{
class Ed25519Fixture final
{
    using PrivateKey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using Context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

public:
    explicit Ed25519Fixture(std::uint8_t testByte) : _key(CreateKey(testByte)) {}

    [[nodiscard]] std::optional<PinnedEvidenceKey> Pinned(ReviewIssuer const& issuer) const
    {
        PinnedEvidenceKey key{issuer, {}};
        auto size = key.publicKey.size();
        if (!_key || EVP_PKEY_get_raw_public_key(_key.get(), key.publicKey.data(), &size) != 1 ||
            size != key.publicKey.size())
            return std::nullopt;
        return key;
    }

    [[nodiscard]] std::string Sign(std::string_view message) const
    {
        Context context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        std::array<unsigned char, 64> signature{};
        auto size = signature.size();
        if (!_key || !context || EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, _key.get()) != 1 ||
            EVP_DigestSign(context.get(), signature.data(), &size,
                reinterpret_cast<unsigned char const*>(message.data()), message.size()) != 1 ||
            size != signature.size())
            return {};
        return {reinterpret_cast<char const*>(signature.data()), size};
    }

private:
    static PrivateKey CreateKey(std::uint8_t testByte)
    {
        // Public deterministic fixture seeds.
        std::array<unsigned char, 32> seed{};
        seed.fill(testByte);
        return PrivateKey(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()),
            EVP_PKEY_free);
    }

    PrivateKey _key;
};
}
