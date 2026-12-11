// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Reservation state machine for client and provider wallet inputs. */

#ifndef DIGIBYTE_PAYMASTER_RESERVATION_H
#define DIGIBYTE_PAYMASTER_RESERVATION_H

#include <paymaster/types.h>
#include <primitives/transaction.h>
#include <pubkey.h>
#include <script/script.h>
#include <serialize.h>
#include <uint256.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace DigiDollar::Paymaster {

enum class SessionState : uint8_t {
    CREATED,
    INPUTS_RESERVED,
    AWAITING_WALLET_UNLOCK,
    AWAITING_USER_SIGNATURE,
    AUTHORIZED,
    DGB_COMMITTING,
    STEMPOOL,
    MEMPOOL,
    CONFIRMED,
    PENDING_PROVIDER,
    FAILED,
    CANCELED_SAFE,
    CONFLICTED,
};

enum class PendingPhase : uint8_t {
    NONE,
    USER_SIGNATURE_SENT,
    PROVIDER_SIGNED_KNOWN,
    PENDING_NETWORK,
    CANCEL_MEMPOOL,
    CLIENT_SIGNATURE_LOCAL, //!< The wallet has not released the USER signature.
};

enum class AttemptState : uint8_t {
    CANDIDATE,
    QUOTED,
    USER_SIGNED,
    USER_PSBT_ACCEPTED,
    PROVIDER_SIGNED,
    FINAL_COMMITTED,
    BROADCAST,
    STEMPOOL,
    MEMPOOL,
    REJECTED,
    QUOTE_EXPIRED,
    AMBIGUOUS,
    CONFLICTED,
};

enum class ReservationRole : uint8_t {
    USER_DD,
    USER_DGB,
    PROVIDER_CARRIER,
    PROVIDER_DGB,
};

/** Original public client order, retained separately from spending authority.
 * It permits an exact replay after restart, never acceptance or signing.
 * Missing legacy records must not be reconstructed from frontend defaults. */
struct ClientPaymentOrder {
    static constexpr uint16_t CURRENT_VERSION{2};
    /** Same field layout as v2, with a different immutable signing order
     * and canonical request hash. */
    static constexpr uint16_t PROVIDER_FIRST_VERSION{3};
    static constexpr uint16_t PROVIDER_FIRST_REPLACEMENT_VERSION{4};
    static constexpr uint16_t MERCHANT_VOUCHER_VERSION{5};
    static constexpr uint16_t SPONSORED_BATCH_VERSION{6};
    static constexpr uint16_t MERCHANT_BATCH_VERSION{7};
    static constexpr uint16_t USER_FIRST_BATCH_VERSION{8};
    static constexpr uint16_t PROVIDER_FIRST_BATCH_VERSION{9};
    static constexpr uint16_t MERCHANT_INVOICE_BATCH_VERSION{10};

    uint16_t version{CURRENT_VERSION};
    uint256 genesis_hash;
    std::string request_id;
    uint256 session_id;
    uint256 canonical_request_hash;
    CScript recipient_script;
    DDCents requested_amount;
    DDCents maximum_service_fee;
    std::vector<COutPoint> user_inputs;
    FeeMode fee_mode{FeeMode::PAYMASTER};
    PrivacyProfile privacy{PrivacyProfile::STANDARD};
    SelectionMode selection{SelectionMode::LOWEST_TOTAL_COST};
    uint8_t maximum_attempts{3};
    bool subtract_fee{false};
    bool send_all{false};
    uint256 preferred_provider;
    uint256 preferred_offer;
    uint256 previous_session_id;
    uint256 merchant_voucher_commitment;
    std::vector<PaymentBatchRecipient> batch_recipients;
    DGBSatoshis maximum_replacement_fee;

    bool AllowsFeeReplacement() const { return (version & FEE_REPLACEMENT_VERSION_FLAG) != 0; }
    uint16_t BaseVersion() const { return version & ~FEE_REPLACEMENT_VERSION_FLAG; }
    bool IsCanonicalBatch() const { return BaseVersion() >= USER_FIRST_BATCH_VERSION && BaseVersion() <= MERCHANT_INVOICE_BATCH_VERSION; }
    bool IsSponsoredBatch() const { return BaseVersion() == SPONSORED_BATCH_VERSION || BaseVersion() == MERCHANT_BATCH_VERSION || IsCanonicalBatch(); }
    bool UsesMerchantVoucher() const { return BaseVersion() == MERCHANT_VOUCHER_VERSION || BaseVersion() == MERCHANT_BATCH_VERSION || BaseVersion() == MERCHANT_INVOICE_BATCH_VERSION; }

    bool IsLinkedOrder() const
    {
        return BaseVersion() == PROVIDER_FIRST_REPLACEMENT_VERSION ||
               (BaseVersion() == PROVIDER_FIRST_BATCH_VERSION && !previous_session_id.IsNull());
    }

    CollaborativeSigningOrder SigningOrder() const
    {
        return BaseVersion() == PROVIDER_FIRST_VERSION || BaseVersion() == PROVIDER_FIRST_REPLACEMENT_VERSION ||
            UsesMerchantVoucher() || (IsSponsoredBatch() && BaseVersion() != USER_FIRST_BATCH_VERSION)
            ? CollaborativeSigningOrder::PROVIDER_FIRST : CollaborativeSigningOrder::USER_FIRST;
    }

    SERIALIZE_METHODS(ClientPaymentOrder, obj)
    {
        READWRITE(obj.version, obj.genesis_hash, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id,
                  obj.canonical_request_hash, obj.recipient_script,
                  obj.requested_amount, obj.maximum_service_fee, obj.user_inputs,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FeeMode::AUTO)>>(obj.fee_mode),
                  Using<EnumByteFormatter<static_cast<uint8_t>(PrivacyProfile::HIGH)>>(obj.privacy),
                  Using<EnumByteFormatter<static_cast<uint8_t>(SelectionMode::PRIVACY_WEIGHTED)>>(obj.selection),
                  obj.maximum_attempts, obj.subtract_fee, obj.send_all);
        if (obj.BaseVersion() >= 2) READWRITE(obj.preferred_provider, obj.preferred_offer);
        if (obj.BaseVersion() >= PROVIDER_FIRST_REPLACEMENT_VERSION) READWRITE(obj.previous_session_id);
        if (obj.UsesMerchantVoucher()) READWRITE(obj.merchant_voucher_commitment);
        if (obj.IsSponsoredBatch()) {
            READWRITE(Using<BoundedVectorFormatter<MAX_PAYMENT_BATCH_RECIPIENTS>>(obj.batch_recipients));
        } else {
            SER_READ(obj, obj.batch_recipients.clear());
        }
        if (obj.AllowsFeeReplacement()) {
            READWRITE(obj.maximum_replacement_fee);
        } else {
            SER_READ(obj, obj.maximum_replacement_fee = DGBSatoshis{});
        }
    }
};

struct PaymentSession {
    static constexpr uint16_t CURRENT_VERSION{4};

    uint16_t version{CURRENT_VERSION};
    std::string request_id;
    uint256 session_id;
    uint256 canonical_request_hash;
    FeeMode fee_mode_requested{FeeMode::DGB};
    FeeMode fee_mode_used{FeeMode::DGB};
    SessionState state{SessionState::CREATED};
    PendingPhase pending_phase{PendingPhase::NONE};
    std::vector<COutPoint> user_inputs;
    std::vector<uint256> attempt_ids;
    int64_t created_at{0};
    int64_t updated_at{0};
    uint256 final_txid;
    bool provider_side{false};
    uint256 recovery_txid;
    /** Original amount entered by the client. In the default mode this is
     * the recipient amount; in subtract mode it is the exact total DD
     * outflow authorized by the client. */
    DDCents requested_amount;
    bool subtract_paymaster_fee_from_amount{false};
    bool send_all_spendable_dd{false};

    SERIALIZE_METHODS(PaymentSession, obj)
    {
        READWRITE(obj.version, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id, obj.canonical_request_hash,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FeeMode::AUTO)>>(obj.fee_mode_requested),
                  Using<EnumByteFormatter<static_cast<uint8_t>(FeeMode::AUTO)>>(obj.fee_mode_used),
                  Using<EnumByteFormatter<static_cast<uint8_t>(SessionState::CONFLICTED)>>(obj.state),
                  Using<EnumByteFormatter<static_cast<uint8_t>(PendingPhase::CLIENT_SIGNATURE_LOCAL)>>(obj.pending_phase),
                  obj.user_inputs, obj.attempt_ids, obj.created_at, obj.updated_at,
                  obj.final_txid, obj.provider_side, obj.recovery_txid,
                  obj.requested_amount,
                  obj.subtract_paymaster_fee_from_amount,
                  obj.send_all_spendable_dd);
    }
};

struct SelfRecoveryRecord {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    std::string request_id;
    uint256 session_id;
    std::vector<COutPoint> user_inputs;
    uint256 recovery_txid;
    uint256 raw_transaction_hash;
    std::vector<unsigned char> final_transaction;
    int64_t created_at{0};

    SERIALIZE_METHODS(SelfRecoveryRecord, obj)
    {
        READWRITE(obj.version, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id, obj.user_inputs,
                  obj.recovery_txid, obj.raw_transaction_hash,
                  obj.final_transaction, obj.created_at);
    }
};

struct InputReservation {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    COutPoint outpoint;
    std::string request_id;
    uint256 session_id;
    ReservationRole role{ReservationRole::USER_DD};
    bool authorization_may_exist{false};
    int64_t created_at{0};

    SERIALIZE_METHODS(InputReservation, obj)
    {
        READWRITE(obj.version, obj.outpoint, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id,
                  Using<EnumByteFormatter<static_cast<uint8_t>(ReservationRole::PROVIDER_DGB)>>(obj.role),
                  obj.authorization_may_exist, obj.created_at);
    }
};

struct IdempotencyTombstone {
    static constexpr uint16_t CURRENT_VERSION{2};

    uint16_t version{CURRENT_VERSION};
    std::string request_id;
    uint256 session_id;
    uint256 canonical_request_hash;
    FeeMode fee_mode_requested{FeeMode::DGB};
    FeeMode fee_mode_used{FeeMode::DGB};
    SessionState final_state{SessionState::FAILED};
    uint256 final_txid;
    DDCents requested_amount;
    bool subtract_paymaster_fee_from_amount{false};
    bool send_all_spendable_dd{false};

    SERIALIZE_METHODS(IdempotencyTombstone, obj)
    {
        READWRITE(obj.version, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id, obj.canonical_request_hash,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FeeMode::AUTO)>>(obj.fee_mode_requested),
                  Using<EnumByteFormatter<static_cast<uint8_t>(FeeMode::AUTO)>>(obj.fee_mode_used),
                  Using<EnumByteFormatter<static_cast<uint8_t>(SessionState::CONFLICTED)>>(obj.final_state),
                  obj.final_txid, obj.requested_amount,
                  obj.subtract_paymaster_fee_from_amount,
                  obj.send_all_spendable_dd);
    }
};

/** A fully client-validated, short-lived provider capacity snapshot. The
 * canonical request is retained on ProviderAttempt so no payment details need
 * to exist in this record. resource_commitment deliberately excludes the
 * provider-chosen snapshot id and binds the actual advertised outpoints,
 * preventing one wallet from accepting the same operational slot for two
 * conflicting live sessions. */
struct ValidatedCapacitySnapshot {
    static constexpr uint16_t CURRENT_VERSION{2};

    uint16_t version{CURRENT_VERSION};
    uint256 snapshot_id;
    uint256 resource_commitment;
    uint256 session_id;
    uint256 attempt_id;
    PaymasterId provider_id;
    uint256 client_nonce;
    uint256 request_hash;
    std::vector<unsigned char> capacity_proof;
    int64_t created_at{0};
    int64_t expires_at{0};
    int64_t validated_at{0};
    /** Null snapshot/resource identifiers still mean "absent". Use a
     * canonical enum default so parent records can durably represent their
     * pre-capacity state; deserialization continues to reject unknown bytes
     * and executable snapshots require the full signed binding. */
    FundingModel funding_model{FundingModel::USER_PAID};
    bool requires_carrier{false};

    SERIALIZE_METHODS(ValidatedCapacitySnapshot, obj)
    {
        READWRITE(obj.version, obj.snapshot_id, obj.resource_commitment,
                  obj.session_id, obj.attempt_id, obj.provider_id,
                  obj.client_nonce, obj.request_hash, obj.capacity_proof,
                  obj.created_at, obj.expires_at, obj.validated_at,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FundingModel::SPONSORED)>>(obj.funding_model),
                  obj.requires_carrier);
    }
};

/** Per-outpoint binding for one live validated capacity snapshot.
 *
 * The database key is (provider_id, outpoint), deliberately independent of
 * asset/role. A provider therefore cannot bind the same output concurrently
 * as DGB in one proof and as a DD carrier in another. The remaining fields
 * are evidence metadata and make replacement/corruption checks fail closed. */
struct CapacityResourceBinding {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    PaymasterId provider_id;
    COutPoint outpoint;
    uint256 snapshot_id;
    uint256 resource_commitment;
    uint256 session_id;
    uint256 attempt_id;
    uint256 proof_hash;
    bool carrier{false};
    uint256 creating_txid;
    int64_t value{0};
    int64_t expires_at{0};

    SERIALIZE_METHODS(CapacityResourceBinding, obj)
    {
        READWRITE(obj.version, obj.provider_id, obj.outpoint,
                  obj.snapshot_id, obj.resource_commitment, obj.session_id,
                  obj.attempt_id, obj.proof_hash, obj.carrier,
                  obj.creating_txid, obj.value, obj.expires_at);
    }
};

/** Durable evidence that a provider-side PMCAPREQ reservation was released
 * only after its signed capacity proof expired. Response and semantic replay
 * indexes remain through the bounded replay horizon and are then compacted
 * atomically; the expired signed envelope is no longer executable. */
struct ProviderCapacityReleaseRecord {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    uint256 request_hash;
    uint256 client_nonce;
    int64_t released_at{0};

    SERIALIZE_METHODS(ProviderCapacityReleaseRecord, obj)
    {
        READWRITE(obj.version, obj.request_hash, obj.client_nonce,
                  obj.released_at);
    }
};

/** The complete local authority granted by a client wallet. This record is
 * built from the user's original request and the fully validated quote before
 * any transaction signature is produced. It intentionally has no field for a
 * client DGB input: such an input is categorically outside this authority. */
struct ClientAuthorizationManifest {
    static constexpr uint16_t CURRENT_VERSION{4};

    uint16_t version{CURRENT_VERSION};
    uint256 manifest_id;
    std::string request_id;
    uint256 session_id;
    PaymasterId provider_id;
    uint256 offer_id;
    uint256 policy_hash;
    uint256 capacity_snapshot_id;
    uint256 capacity_resource_commitment;
    FundingModel funding_model{FundingModel::SPONSORED};
    SponsorshipScope sponsorship_scope{SponsorshipScope::PUBLIC};
    std::vector<COutPoint> user_dd_inputs;
    CScript recipient_script;
    DDCents recipient_amount;
    CScript user_dd_change_script;
    DDCents maximum_service_fee;
    DDCents service_fee;
    int64_t expires_at{0};
    uint256 unsigned_txid;
    uint256 template_commitment;
    /** Exact redacted PMCAPREQ and signed PMCAPRESP bindings. */
    uint256 capacity_client_nonce;
    uint256 capacity_request_hash;
    uint256 capacity_proof_hash;
    /** Original local RPC/Qt order, already covered by every user input proof
     * through PaymentIntent v2, repeated here for the immediate spend
     * firewall and durable audit trail. */
    uint256 canonical_request_hash;
    FeeMode requested_fee_mode{FeeMode::PAYMASTER};
    PrivacyProfile privacy_profile{PrivacyProfile::STANDARD};
    SelectionMode selection_mode{SelectionMode::LOWEST_TOTAL_COST};
    /** Wallet-local gross/net authorization. These fields never cross the
     * Paymaster wire protocol, but their manifest commitment is checked
     * immediately before every client signature and recovery action. */
    DDCents requested_amount;
    bool subtract_paymaster_fee_from_amount{false};
    bool send_all_spendable_dd{false};

    SERIALIZE_METHODS(ClientAuthorizationManifest, obj)
    {
        READWRITE(obj.version, obj.manifest_id, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id,
                  obj.provider_id, obj.offer_id, obj.policy_hash,
                  obj.capacity_snapshot_id, obj.capacity_resource_commitment,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FundingModel::SPONSORED)>>(obj.funding_model),
                  Using<EnumByteFormatter<static_cast<uint8_t>(SponsorshipScope::RESTRICTED)>>(obj.sponsorship_scope),
                  obj.user_dd_inputs, obj.recipient_script, obj.recipient_amount,
                  obj.user_dd_change_script, obj.maximum_service_fee,
                  obj.service_fee, obj.expires_at, obj.unsigned_txid,
                  obj.template_commitment, obj.capacity_client_nonce,
                  obj.capacity_request_hash, obj.capacity_proof_hash,
                  obj.canonical_request_hash,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FeeMode::AUTO)>>(obj.requested_fee_mode),
                  Using<EnumByteFormatter<static_cast<uint8_t>(PrivacyProfile::HIGH)>>(obj.privacy_profile),
                  Using<EnumByteFormatter<static_cast<uint8_t>(SelectionMode::PRIVACY_WEIGHTED)>>(obj.selection_mode),
                  obj.requested_amount,
                  obj.subtract_paymaster_fee_from_amount,
                  obj.send_all_spendable_dd);
    }
};

/** The complete local authority granted by a provider wallet. Scripts in
 * this record are generated by that wallet before quote signing. Empty
 * vectors mean the corresponding optional role is forbidden; otherwise they
 * contain exactly one value. */
struct ProviderAuthorizationManifest {
    static constexpr uint16_t CURRENT_VERSION{2};

    uint16_t version{CURRENT_VERSION};
    uint256 manifest_id;
    std::string request_id;
    uint256 session_id;
    PaymasterId provider_id;
    uint256 intent_hash;
    FundingModel funding_model{FundingModel::SPONSORED};
    SponsorshipScope sponsorship_scope{SponsorshipScope::PUBLIC};
    std::vector<COutPoint> provider_dgb_inputs;
    std::vector<COutPoint> provider_carrier_inputs;
    std::vector<CScript> carrier_return_scripts;
    std::vector<CScript> provider_fee_scripts;
    std::vector<CScript> dgb_change_scripts;
    DDCents service_fee;
    DGBSatoshis network_fee;
    uint256 safety_policy_hash;
    /** Exact wallet-local safety-ledger reservation that must exist before
     * this authority can create a provider signature.  The reservation id is
     * the protocol commit key, while maximum_network_fee is the worst-case
     * DGB debit atomically reserved for that key. */
    uint256 budget_reservation_id;
    DGBSatoshis maximum_network_fee;
    int64_t expires_at{0};
    uint256 unsigned_txid;
    uint256 template_commitment;

    SERIALIZE_METHODS(ProviderAuthorizationManifest, obj)
    {
        READWRITE(obj.version, obj.manifest_id, LIMITED_STRING(obj.request_id, MAX_REQUEST_ID_LENGTH), obj.session_id,
                  obj.provider_id, obj.intent_hash,
                  Using<EnumByteFormatter<static_cast<uint8_t>(FundingModel::SPONSORED)>>(obj.funding_model),
                  Using<EnumByteFormatter<static_cast<uint8_t>(SponsorshipScope::RESTRICTED)>>(obj.sponsorship_scope),
                  obj.provider_dgb_inputs, obj.provider_carrier_inputs,
                  obj.carrier_return_scripts, obj.provider_fee_scripts,
                  obj.dgb_change_scripts, obj.service_fee, obj.network_fee,
                  obj.safety_policy_hash, obj.budget_reservation_id,
                  obj.maximum_network_fee, obj.expires_at, obj.unsigned_txid,
                  obj.template_commitment);
    }
};

struct ProviderAttempt {
    static constexpr uint16_t CURRENT_VERSION{15};
    /** A provider-first quote uses the same outer layout, with the signing
     * order pinned by the record version and the signed quote request. */
    static constexpr uint16_t PROVIDER_FIRST_VERSION{16};

    static constexpr bool SupportsVersion(uint16_t version)
    {
        return version == CURRENT_VERSION || version == PROVIDER_FIRST_VERSION;
    }

    uint16_t version{CURRENT_VERSION};
    uint256 session_id;
    uint256 attempt_id;
    PaymasterId provider_id;
    XOnlyPubKey provider_identity_key;
    std::string provider_endpoint;
    PrivacyProfile privacy_profile{PrivacyProfile::STANDARD};
    AttemptState state{AttemptState::CANDIDATE};
    uint256 commit_key;
    uint256 client_nonce;
    uint256 intent_hash;
    uint256 quote_id;
    uint256 unsigned_txid;
    uint256 template_commitment;
    uint256 sponsorship_capability_hash;
    std::vector<unsigned char> capacity_request;
    ValidatedCapacitySnapshot capacity_snapshot;
    ClientAuthorizationManifest client_manifest;
    ProviderAuthorizationManifest provider_manifest;
    /** Wallet-HMAC pseudonym of the process-local origin netgroup. Never a
     * raw IP address; required only for newly created provider-side quotes. */
    uint256 provider_netgroup_bucket;
    std::vector<unsigned char> unsigned_intent;
    std::vector<unsigned char> quote_request;
    std::vector<unsigned char> signed_quote;
    std::vector<unsigned char> unsigned_transaction;
    std::vector<unsigned char> unsigned_psbt;
    std::vector<ReservationRole> input_roles;
    std::vector<unsigned char> user_signed_psbt;
    std::vector<unsigned char> final_transaction;
    uint256 final_txid;
    int64_t quote_expires_at{0};
    int64_t retry_until{0};
    int64_t created_at{0};
    int64_t updated_at{0};
    /** Explicit local approval of the exact client authorization manifest. */
    uint256 accepted_client_manifest_id;
    int64_t client_manifest_accepted_at{0};
    /** Time at which the provider input signature was created. This is a
     * durable authorization boundary, not the later database-commit time. */
    int64_t provider_signed_at{0};
    /** For v15, a canonical FINAL_COMMITTED PaymasterResult prepared at
     * provider_signed_at. For v16, the canonical identity-signed
     * ProviderFirstSignatureResponse, kept with the quoted attempt until
     * settlement. The record version determines the only permitted encoding. */
    std::vector<unsigned char> provider_signed_result;
    /** First canonical provider-signed capacity claim observed for this exact
     * client attempt. This is an equivocation/replay barrier only: it is never
     * a validated Capacity snapshot and grants no spending authority. */
    std::vector<unsigned char> capacity_proof_claim_candidate;
    /** First canonical provider-signed quote claim observed for this exact
     * client attempt. This is evidence-only and must never substitute for the
     * fully validated signed_quote or an authorization manifest. */
    std::vector<unsigned char> quote_response_claim_candidate;

    CollaborativeSigningOrder SigningOrder() const
    {
        return version == PROVIDER_FIRST_VERSION ? CollaborativeSigningOrder::PROVIDER_FIRST
                                                 : CollaborativeSigningOrder::USER_FIRST;
    }

    SERIALIZE_METHODS(ProviderAttempt, obj)
    {
        READWRITE(obj.version, obj.session_id, obj.attempt_id, obj.provider_id,
                  obj.provider_identity_key,
                  obj.provider_endpoint,
                  Using<EnumByteFormatter<static_cast<uint8_t>(PrivacyProfile::HIGH)>>(obj.privacy_profile),
                  Using<EnumByteFormatter<static_cast<uint8_t>(AttemptState::CONFLICTED)>>(obj.state),
                  obj.commit_key, obj.client_nonce, obj.intent_hash, obj.quote_id,
                  obj.unsigned_txid, obj.template_commitment,
                  obj.sponsorship_capability_hash, obj.capacity_request,
                  obj.capacity_snapshot, obj.client_manifest,
                  obj.provider_manifest, obj.provider_netgroup_bucket,
                  obj.unsigned_intent,
                  obj.quote_request,
                  obj.signed_quote, obj.unsigned_transaction,
                  obj.unsigned_psbt,
                  Using<VectorFormatter<EnumByteFormatter<static_cast<uint8_t>(ReservationRole::PROVIDER_DGB)>>>(obj.input_roles),
                  obj.user_signed_psbt, obj.final_transaction, obj.final_txid,
                  obj.quote_expires_at, obj.retry_until, obj.created_at,
                  obj.updated_at, obj.accepted_client_manifest_id,
                  obj.client_manifest_accepted_at, obj.provider_signed_at,
                  obj.provider_signed_result,
                  obj.capacity_proof_claim_candidate,
                  obj.quote_response_claim_candidate);
    }
};

struct ProviderCommitRecord {
    static constexpr uint16_t CURRENT_VERSION{1};
    static constexpr uint16_t FEE_REPLACEMENT_VERSION{2};
    static constexpr size_t MAX_REPLACEMENT_AUTHORIZATION_BYTES{1024 * 1024};

    uint16_t version{CURRENT_VERSION};
    uint256 commit_key;
    PaymasterId provider_id;
    uint256 quote_id;
    uint256 template_commitment;
    uint256 final_txid;
    uint256 raw_transaction_hash;
    std::vector<unsigned char> final_transaction;
    std::vector<COutPoint> provider_inputs;
    int64_t committed_at{0};
    int64_t retry_until{0};
    /** Canonical client approval and provider witness response for a confirmed replacement. */
    std::vector<unsigned char> replacement_authorization;

    static bool SupportsVersion(uint16_t value)
    {
        return value == CURRENT_VERSION || value == FEE_REPLACEMENT_VERSION;
    }

    bool HasReplacementAuthorization() const { return version == FEE_REPLACEMENT_VERSION; }

    bool HasValidReplacementAuthorization() const
    {
        return HasReplacementAuthorization()
            ? !replacement_authorization.empty() && replacement_authorization.size() <= MAX_REPLACEMENT_AUTHORIZATION_BYTES
            : replacement_authorization.empty();
    }

    SERIALIZE_METHODS(ProviderCommitRecord, obj)
    {
        READWRITE(obj.version, obj.commit_key, obj.provider_id, obj.quote_id,
                  obj.template_commitment, obj.final_txid, obj.raw_transaction_hash,
                  obj.final_transaction, obj.provider_inputs, obj.committed_at, obj.retry_until);
        if (obj.HasReplacementAuthorization()) {
            READWRITE(Using<BoundedVectorFormatter<MAX_REPLACEMENT_AUTHORIZATION_BYTES>>(obj.replacement_authorization));
        } else {
            SER_READ(obj, obj.replacement_authorization.clear());
        }
    }
};

struct UserAuthorizationRecord {
    static constexpr uint16_t CURRENT_VERSION{1};

    uint16_t version{CURRENT_VERSION};
    uint256 commit_key;
    uint256 attempt_id;
    uint256 canonical_psbt_hash;
    int64_t accepted_at{0};
    int64_t retry_until{0};

    SERIALIZE_METHODS(UserAuthorizationRecord, obj)
    {
        READWRITE(obj.version, obj.commit_key, obj.attempt_id,
                  obj.canonical_psbt_hash, obj.accepted_at, obj.retry_until);
    }
};

bool IsTerminal(SessionState state);
bool CanTransition(SessionState from, SessionState to);
/** Ordinary attempt workflow, one step at a time. Evidence-backed adoption
 * that may skip steps has its own named rule below and is never inferred. */
bool CanTransition(AttemptState from, AttemptState to);
/** A validated provider final result for the exact template proves that the
 * provider accepted and signed the user's PSBT, even when the acceptance reply
 * was lost or a negative reply made the attempt ambiguous. Only that evidence
 * moves USER_SIGNED, USER_PSBT_ACCEPTED or AMBIGUOUS to PROVIDER_SIGNED. */
bool CanAdoptProviderFinal(AttemptState from);

// The rules below name the evidence-backed paths beside the workflow. They
// check states only; each caller must still prove the evidence from its
// records. Stores apply every rule through ApplyState below.

/** The node, not a provider reply, reports where a session's exact payment
 * or recovery final is. Only a session that may hold a final (AUTHORIZED or
 * later, including CONFIRMED, CANCELED_SAFE and CONFLICTED) is observed, and
 * the result is STEMPOOL, MEMPOOL, CONFIRMED, PENDING_PROVIDER (not seen, or
 * a recovery in the mempool), CANCELED_SAFE or CONFLICTED. Observation may
 * skip workflow steps, and after a reorganization it may leave CONFIRMED,
 * CANCELED_SAFE or CONFLICTED because the active chain decides. It never
 * yields FAILED or a state before AUTHORIZED, so it cannot release inputs. */
bool CanApplyChainObservation(SessionState from, SessionState to);
/** The node's report on an attempt's exact final: BROADCAST (kept, not
 * seen), STEMPOOL, MEMPOOL (in the mempool or confirmed) or CONFLICTED.
 * Only an attempt that holds that final is observed: PROVIDER_SIGNED, a
 * later network state or CONFLICTED. Forward skips and demotions after a
 * reorganization stay inside these states and never reach REJECTED,
 * AMBIGUOUS or a state before the provider signature. */
bool CanApplyChainObservation(AttemptState from, AttemptState to);

/** Whose inputs an unsigned closure releases. */
enum class ClosureSide : uint8_t {
    CLIENT,   //!< the user's inputs; the user must not have signed
    PROVIDER, //!< the provider's inputs; the provider must not have signed
};

/** Ending an attempt without a final, as REJECTED or QUOTE_EXPIRED. A
 * client ends CANDIDATE (as REJECTED) and QUOTED attempts. A provider ends
 * QUOTED, USER_SIGNED and USER_PSBT_ACCEPTED attempts, because the user's
 * signature cannot complete without its own. A closed attempt keeps its
 * state, except that an expired quote may be recorded as REJECTED when the
 * client moves on to another provider. */
bool CanCloseUnsigned(ClosureSide side, AttemptState from, AttemptState to);
/** Closing a session as FAILED, which releases that side's inputs. A client
 * closes a session before PENDING_PROVIDER. A provider may also close a
 * PENDING_PROVIDER session whose attempt it never signed. A session that
 * may hold a final, or is already terminal, is never closed this way. */
bool CanCloseUnsigned(ClosureSide side, SessionState from);
/** An unsigned client order whose attempt ended returns to INPUTS_RESERVED
 * and keeps its inputs, so it can try another provider. Only states before
 * PENDING_PROVIDER qualify. */
bool CanReturnUnsignedToReservation(SessionState from);

/** The named rule that authorizes one state change. */
enum class StateRule : uint8_t {
    WORKFLOW,                  //!< CanTransition
    PROVIDER_FINAL,            //!< CanAdoptProviderFinal; attempts only, to PROVIDER_SIGNED
    CHAIN_OBSERVATION,         //!< CanApplyChainObservation
    CLIENT_UNSIGNED_CLOSURE,   //!< CanCloseUnsigned(CLIENT, ...); a session closes as FAILED
    PROVIDER_UNSIGNED_CLOSURE, //!< CanCloseUnsigned(PROVIDER, ...); a session closes as FAILED
    RETURN_TO_RESERVATION,     //!< CanReturnUnsignedToReservation; sessions only
    CLIENT_LOCAL_SIGNATURE_CLOSURE, //!< Store proved the signature remained local.
    PROVIDER_FIRST_CONFLICT,   //!< Store proved a mature conflict with the provider-signed template.
    PROVIDER_FIRST_CONFIRMED,  //!< Store proved the provider-signed payment on the active chain.
};
/** Whether `rule` allows from -> to. An unchanged known state is always
 * allowed, because it changes nothing. A rule that does not apply to the
 * record type allows nothing else. */
bool StateRuleAllows(StateRule rule, SessionState from, SessionState to);
bool StateRuleAllows(StateRule rule, AttemptState from, AttemptState to);
/** The only way stores change a persisted state. Applies `to` when `rule`
 * allows it from the current state; otherwise the record stays unchanged. */
[[nodiscard]] bool ApplyState(PaymentSession& session, SessionState to, StateRule rule);
[[nodiscard]] bool ApplyState(ProviderAttempt& attempt, AttemptState to, StateRule rule);
/** The unsigned-closure rule for the side that owns `session`. */
StateRule UnsignedClosureRule(const PaymentSession& session);
/** A tombstone stands for a session that already ended, so its fields are
 * restored without a transition. The database accepts only tombstones with a
 * terminal state. Other session fields are left as they are. */
void RestoreSessionFromTombstone(PaymentSession& session, const IdempotencyTombstone& tombstone);

std::string_view SessionStateName(SessionState state);
/** Inverse of SessionStateName; nullopt for any other text. */
std::optional<SessionState> ParseSessionStateName(std::string_view name);
std::string_view PendingPhaseName(PendingPhase phase);
std::string_view AttemptStateName(AttemptState state);

/** Seconds an interactive frontend drives one send, retry or recovery before
 * it stops and only observes the session. */
static constexpr int64_t CLIENT_ACTIVE_SEND_SECONDS{120};
constexpr bool IsClientActiveSendExpired(std::chrono::milliseconds elapsed)
{
    return elapsed >= std::chrono::seconds{CLIENT_ACTIVE_SEND_SECONDS};
}
/** When a frontend should suggest returning the payment to the wallet: at
 * once (0) for a failed or conflicted session, after the active send window
 * for an authorized payment still waiting for its provider, otherwise never.
 * The session's allowed actions still decide what may run. */
std::optional<int64_t> ClientRecoverySuggestedAt(SessionState state, int64_t created_at);

} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_RESERVATION_H
