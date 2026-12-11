// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Chainstate-backed validation for provider capacity and input control. */

#ifndef DIGIBYTE_PAYMASTER_VALIDATION_H
#define DIGIBYTE_PAYMASTER_VALIDATION_H

#include <paymaster/directory.h>
#include <paymaster/recovery.h>
#include <paymaster/sponsorship.h>
#include <paymaster/wire.h>

#include <cstdint>
#include <string>

class ChainstateManager;
class CCoinsViewCache;
class CTransaction;
namespace Consensus { struct Params; }

namespace DigiDollar::Paymaster {

class ExactFinalPreflight;

struct MaturePaymasterExpiry {
    uint256 tip;
    int last_valid_height;
};

/** Positive evidence that none of the authorized same-input variants is in
 * the active chain. The caller authenticates the template and all variants,
 * supplies the active tip and coin view, and holds cs_main through use. */
std::optional<MaturePaymasterExpiry> ProveMaturePaymasterExpiry(
    const CollaborativePSBTTemplate& trusted, const Consensus::Params& consensus,
    const uint256& tip_hash, int tip_height, const CCoinsViewCache& coins);

/** Evidence issued only by the canonical exact-final preflight that a final
 * transaction is present locally, as these bytes or as a witness variant of the
 * same template that the node validated. It is bound to the exact bytes,
 * chainstate and observed tip; it grants no new signing authority and is not
 * persisted. */
class ExactFinalTransactionProof final {
public:
    const CTransaction& Transaction() const { return *m_transaction; }
    bool Matches(const ChainstateManager& chainman, std::string& error) const;
    bool Matches(const CTransaction& transaction, const ChainstateManager& chainman,
                 std::string& error) const;

private:
    friend class ExactFinalPreflight;
    ExactFinalTransactionProof(const CTransactionRef& transaction,
                               const ChainstateManager& chainman, const uint256& tip)
        : m_transaction{transaction}, m_chainman{&chainman}, m_tip{tip} {}
    CTransactionRef m_transaction;
    const ChainstateManager* m_chainman;
    uint256 m_tip;
};

/** Whether `observed` carries the same signed template as `expected`: equal
 * txid and identical serialization without witness data. Such a copy spends
 * the same inputs to the same outputs. It may stand in for the exact final
 * only when the node itself validated it, in a pool or an active-chain block. */
bool IsSameSignedFinalTemplate(const CTransaction& observed, const CTransaction& expected);

uint256 GetAdmissionControlHash(const PaymasterId& provider_id,
                                uint64_t sequence,
                                const uint256& reference_block,
                                const COutPoint& outpoint,
                                int64_t expires_at,
                                bool carrier);

/** Validate current, confirmed, disjoint admission UTXOs and their control
 * signatures. This is intentionally separate from cheap envelope validation.
 */
bool ValidateAdmissionProofs(const Announcement& announcement,
                             const ChainstateManager& chainman,
                             std::string& error);

/** Validate the non-gossiped admission reserve in a restricted descriptor
 * with the same chainstate and control-signature rules as public discovery. */
bool ValidateRestrictedAdmissionProofs(const RestrictedServiceDescriptor& descriptor,
                                       const XOnlyPubKey& provider_identity_key,
                                       const ChainstateManager& chainman,
                                       std::string& error);

/** Complete node-side capacity validation against one coherent active-chain
 * view, including creating transactions, exact outputs/amounts, unspentness,
 * mempool conflicts, P2TR output keys and all provider signatures. */
bool ValidateCapacityProofAgainstChainstate(
    const PaymasterCapacityProof& proof,
    const PaymasterCapacityRequest& request,
    const XOnlyPubKey& provider_identity_key,
    const ChainstateManager& chainman,
    int64_t now,
    std::string& error,
    const ExactFinalTransactionProof* final_proof = nullptr);

/** Revalidate the Capacity authority behind an exact, already signed retry.
 * Cryptographic envelopes are checked at authorization_time, while reference
 * block membership, creating outputs, values, scripts, output keys,
 * unspentness and mempool conflicts are checked against the current
 * chainstate at observation_time. An old but still-active reference block is
 * accepted here because it was recent when the manifest was authorized. */
bool ValidateAuthorizedCapacityRetryAgainstChainstate(
    const PaymasterCapacityProof& proof,
    const PaymasterCapacityRequest& request,
    const XOnlyPubKey& provider_identity_key,
    const ChainstateManager& chainman,
    int64_t authorization_time,
    int64_t observation_time,
    const ExactFinalTransactionProof* final_proof,
    std::string& error);

bool BuildAlternativeRecoveryTemplateAgainstChainstate(
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t now,
    AlternativeRecoveryTemplate& result,
    std::string& error);

bool ValidateAlternativeRecoveryResponseTemplateAgainstChainstate(
    const AlternativeRecoveryResponse& response,
    const AlternativeRecoveryRequest& request,
    const XOnlyPubKey& provider_identity_key,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t now,
    AlternativeRecoveryTemplate& trusted,
    PartiallySignedTransaction& unsigned_psbt,
    std::string& error,
    const ExactFinalTransactionProof* final_proof = nullptr);

/** Durable counterpart for an already authorized alternative-recovery
 * response. No new signature authority is created at observation_time.
 * Historical reconstruction requires evidence from the canonical exact-final
 * preflight. Historical prevouts are reconstructed only in a disposable view;
 * the full final witness must match the rebuilt authorized template. */
bool ValidateAuthorizedAlternativeRecoveryResponseTemplateAgainstChainstate(
    const AlternativeRecoveryResponse& response,
    const AlternativeRecoveryRequest& request,
    const XOnlyPubKey& provider_identity_key,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t authorization_time,
    int64_t observation_time,
    const ExactFinalTransactionProof* final_proof,
    AlternativeRecoveryTemplate& trusted,
    PartiallySignedTransaction& unsigned_psbt,
    std::string& error);

bool ValidateAlternativeRecoveryPSBTAgainstChainstate(
    const PartiallySignedTransaction& candidate,
    const AlternativeRecoveryTemplate& trusted,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t now,
    CollaborativeSignatureStage expected_stage,
    std::string& error);

bool ValidateAlternativeRecoverySubmitAgainstChainstate(
    const AlternativeRecoverySubmit& submit,
    const AlternativeRecoveryResponse& response,
    const AlternativeRecoveryTemplate& trusted,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t now,
    PartiallySignedTransaction& user_psbt,
    std::string& error,
    const ExactFinalTransactionProof* final_proof = nullptr);

/** Durable counterpart for an exact already-user-signed recovery submit. */
bool ValidateAuthorizedAlternativeRecoverySubmitAgainstChainstate(
    const AlternativeRecoverySubmit& submit,
    const AlternativeRecoveryResponse& response,
    const AlternativeRecoveryTemplate& trusted,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t authorization_time,
    int64_t observation_time,
    const ExactFinalTransactionProof* final_proof,
    PartiallySignedTransaction& user_psbt,
    std::string& error);

bool ValidateFinalAlternativeRecoveryAgainstChainstate(
    const CMutableTransaction& final_transaction,
    const uint256& expected_wtxid,
    const AlternativeRecoveryTemplate& trusted,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t now,
    const ExactFinalTransactionProof* final_proof,
    std::string& error);

/** Full final-transaction firewall for an already authorized alternative
 * recovery, with current chainstate and historical envelope authority. */
bool ValidateAuthorizedFinalAlternativeRecoveryAgainstChainstate(
    const CMutableTransaction& final_transaction,
    const uint256& expected_wtxid,
    const AlternativeRecoveryTemplate& trusted,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t authorization_time,
    int64_t observation_time,
    const ExactFinalTransactionProof* final_proof,
    std::string& error);

/** Complete client-side final-result firewall: authenticate and bind the
 * result envelope, then validate the exact transaction/witness against current
 * chainstate and the freshly rebuilt recovery authority. */
bool ValidateFinalAlternativeRecoveryResultAgainstChainstate(
    const AlternativeRecoveryResultMessage& message,
    const AlternativeRecoveryResponse& response,
    const XOnlyPubKey& provider_identity_key,
    uint64_t minimum_sequence,
    const AlternativeRecoveryTemplate& trusted,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t now,
    const ExactFinalTransactionProof* final_proof,
    std::string& error);

/** Validate a durable recovery result at the current observation time while
 * rebuilding its immutable signing authority at the earlier instant at which
 * it was explicitly accepted. This split is required for safe restart/retry
 * after the response TTL without treating expiry as fresh authorization. */
bool ValidateDurableAlternativeRecoveryResultAgainstChainstate(
    const AlternativeRecoveryResultMessage& message,
    const AlternativeRecoveryResponse& response,
    const XOnlyPubKey& provider_identity_key,
    uint64_t minimum_sequence,
    const AlternativeRecoveryTemplate& trusted,
    const AlternativeRecoveryParameters& parameters,
    const CChainParams& chain_params,
    const ChainstateManager& chainman,
    int64_t authorization_time,
    int64_t observation_time,
    const ExactFinalTransactionProof* final_proof,
    std::string& error);

} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_VALIDATION_H
