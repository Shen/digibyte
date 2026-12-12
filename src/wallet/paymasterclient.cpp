// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#include <wallet/paymasterclient.h>
#include <wallet/paymasterclientview.h>
#include <wallet/paymasterservice.h>
#include <wallet/paymasterapplication_internal.h>
#include <paymaster/error.h>
#include <base58.h>
#include <chainparams.h>
#include <coins.h>
#include <common/args.h>
#include <digidollar/validation.h>
#include <hash.h>
#include <index/txindex.h>
#include <interfaces/chain.h>
#include <key.h>
#include <key_io.h>
#include <logging.h>
#include <net.h>
#include <netbase.h>
#include <netmessagemaker.h>
#include <node/context.h>
#include <node/transaction.h>
#include <oracle/bundle_manager.h>
#include <paymaster/client.h>
#include <paymaster/directory.h>
#include <paymaster/manager.h>
#include <paymaster/protocol.h>
#include <paymaster/reservation.h>
#include <paymaster/validation.h>
#include <random.h>
#include <streams.h>
#include <version.h>
#include <wallet/coincontrol.h>
#include <wallet/context.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterprovider.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/paymasterstore.h>
#include <wallet/spend.h>
#include <util/overflow.h>
#include <util/strencodings.h>
#include <util/time.h>
#include <validation.h>
#include <algorithm>
#include <exception>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string_view>

namespace wallet::paymaster_app {
using namespace DigiDollar::Paymaster;


// Preserve the existing v1 hash bytes, including the original selected inputs.
// Both entry points must enforce the same binding on every retry.
uint256 CanonicalClientRequestHash(
    const ClientPaymentOptions& input, DDCents order_amount,
    const std::vector<COutPoint>& inputs)
{
    std::optional<XOnlyPubKey> identity_key;
    std::optional<RestrictedServiceDescriptor> descriptor;
    std::optional<SponsorshipCapability> capability;
    if (input.identity_key || input.descriptor || input.capability) {
        if (input.signing_order == CollaborativeSigningOrder::PROVIDER_FIRST) {
            throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_INVALID_SIGNING_ORDER");
        }
        if (!input.identity_key || !input.descriptor || !input.capability || input.identity_key->size() != 32) {
            throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_INVALID_RESTRICTED_IDENTITY");
        }
        identity_key.emplace(MakeUCharSpan(*input.identity_key));
        descriptor.emplace();
        capability.emplace();
        std::string error;
        // Reconstruct the original binding, including expired historical
        // Restricted artifacts. This grants no fresh sponsorship authority and
        // must not depend on current policy, scope availability or wall time.
        if (!identity_key->IsFullyValid() ||
            !DeserializePaymasterBytes(*input.descriptor, "RESTRICTED_DESCRIPTOR", *descriptor, error) ||
            !DeserializePaymasterBytes(*input.capability, "SPONSORSHIP_CAPABILITY", *capability, error)) {
            throw ApplicationError(ErrorKind::DESERIALIZATION,
                                   error.empty() ? "PAYMASTER_INVALID_RESTRICTED_IDENTITY" : error);
        }
    }
    const CScript recipient_script = input.batch_recipients.empty()
        ? GetScriptForDestination(CDigiDollarAddress{input.address}.GetDigiDollarDestination()) : CScript{};
    const auto public_hash{CanonicalClientRequestHash(
        input.request_id, recipient_script,
        order_amount, DDCents{input.fee_cap}, inputs, input.mode,
        input.privacy, input.selection, input.maximum_attempts,
        input.subtract_fee, input.send_all, identity_key, descriptor, capability)};
    const auto hash = input.merchant_voucher
        ? MerchantVoucherClientRequestHash(public_hash, GetMerchantVoucherSignatureHash(*input.merchant_voucher)) : public_hash;
    const auto order_hash = input.canonical_batch ? BatchClientRequestHash(hash, input.batch_recipients, input.signing_order, input.previous_session_id)
        : !input.batch_recipients.empty() ? SponsoredBatchClientRequestHash(hash, input.batch_recipients)
        : !input.merchant_voucher && input.signing_order == CollaborativeSigningOrder::PROVIDER_FIRST
            ? ProviderFirstClientRequestHash(hash, input.previous_session_id) : hash;
    return ReplacementCapClientRequestHash(order_hash, input.maximum_replacement_fee);
}

std::optional<ClientPaymentOrder> BuildClientPaymentOrder(
    const ClientPaymentOptions& input, DDCents amount,
    const std::vector<COutPoint>& inputs)
{
    if (input.identity_key || input.descriptor || input.capability) return std::nullopt;
    ClientPaymentOrder order;
    order.batch_recipients = input.batch_recipients;
    order.previous_session_id = input.previous_session_id;
    if (input.merchant_voucher) {
        order.merchant_voucher_commitment = GetMerchantVoucherSignatureHash(*input.merchant_voucher);
    }
    if (input.canonical_batch) {
        if (input.merchant_voucher) {
            order.version = ClientPaymentOrder::MERCHANT_INVOICE_BATCH_VERSION;
        } else {
            order.version = input.signing_order == CollaborativeSigningOrder::PROVIDER_FIRST
                ? ClientPaymentOrder::PROVIDER_FIRST_BATCH_VERSION : ClientPaymentOrder::USER_FIRST_BATCH_VERSION;
        }
    } else if (input.merchant_voucher) {
        order.version = input.batch_recipients.empty() ? ClientPaymentOrder::MERCHANT_VOUCHER_VERSION
                                                       : ClientPaymentOrder::MERCHANT_BATCH_VERSION;
    } else if (!input.batch_recipients.empty()) {
        order.version = ClientPaymentOrder::SPONSORED_BATCH_VERSION;
    } else if (!input.previous_session_id.IsNull()) {
        order.version = ClientPaymentOrder::PROVIDER_FIRST_REPLACEMENT_VERSION;
    } else if (input.signing_order == CollaborativeSigningOrder::PROVIDER_FIRST) {
        order.version = ClientPaymentOrder::PROVIDER_FIRST_VERSION;
    }
    if (input.maximum_replacement_fee.value != 0) {
        order.version |= FEE_REPLACEMENT_VERSION_FLAG;
        order.maximum_replacement_fee = input.maximum_replacement_fee;
    }
    order.genesis_hash = Params().GenesisBlock().GetHash();
    order.request_id = input.request_id;
    order.canonical_request_hash = CanonicalClientRequestHash(input, amount, inputs);
    if (input.batch_recipients.empty()) {
        order.recipient_script = GetScriptForDestination(CDigiDollarAddress{input.address}.GetDigiDollarDestination());
    }
    order.requested_amount = amount;
    order.maximum_service_fee = DDCents{input.fee_cap};
    order.user_inputs = inputs;
    order.fee_mode = input.mode;
    order.privacy = input.privacy;
    order.selection = input.selection;
    order.maximum_attempts = input.maximum_attempts;
    order.subtract_fee = input.subtract_fee;
    order.send_all = input.send_all;
    order.preferred_provider = input.preferred_provider.value_or(uint256{});
    order.preferred_offer = input.preferred_offer.value_or(uint256{});
    return order;
}

std::optional<ClientPaymentReplay> LoadClientPaymentReplay(
    CWallet& wallet, PaymasterStore& store, const ClientPaymentOptions& input,
    DDCents amount, const std::vector<COutPoint>* requested_inputs)
{
    LOCK(wallet.cs_wallet);
    ClientPaymentReplay replay;
    if (!FindClientSession(input.request_id, store, replay.session)) return std::nullopt;
    const PaymentSession& session = replay.session;
    if (session.provider_side) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_CLIENT_SESSION_REQUIRED");
    }
    ClientPaymentOrder selection_order;
    const auto selection_status = store.GetClientPaymentOrderWithStatus(input.request_id, selection_order);
    // Optional metadata cannot hide an exact accepted/signed retry when the
    // caller still has the original arguments. Any new selection below requires
    // a fully validated current order; unreadable metadata never grants it.
    if (selection_status == DatabaseReadStatus::FOUND && selection_order.version >= 2) {
        const bool merchant{selection_order.UsesMerchantVoucher()};
        const auto provider{input.merchant_voucher ? input.merchant_voucher->provider_id
                                                  : input.preferred_provider.value_or(uint256{})};
        const auto offer{merchant && !input.preferred_offer ? selection_order.preferred_offer
                                                           : input.preferred_offer.value_or(uint256{})};
        if (merchant != input.merchant_voucher.has_value() || selection_order.preferred_provider != provider ||
            selection_order.preferred_offer != offer) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_REQUEST_ID_CONFLICT");
        }
    }
    if (requested_inputs) {
        replay.original_inputs = *requested_inputs;
    } else if (!session.user_inputs.empty()) {
        replay.original_inputs = session.user_inputs;
    } else {
        std::string error;
        const auto order = LoadClientPaymentOrder(store, session, error);
        if (!order) {
            throw ApplicationError(ErrorKind::WALLET,
                IsTerminal(session.state) || error == "PAYMASTER_CLIENT_ORDER_UNAVAILABLE"
                    ? "PAYMASTER_SESSION_DETAILS_UNAVAILABLE" : error);
        }
        replay.original_inputs = order->user_inputs;
    }
    if (replay.original_inputs.empty() ||
        CanonicalClientRequestHash(input, amount, replay.original_inputs) != session.canonical_request_hash ||
        input.mode != session.fee_mode_requested ||
        (session.requested_amount.value == 0
             ? (input.subtract_fee || input.send_all)
             : (session.requested_amount != amount ||
                session.subtract_paymaster_fee_from_amount != input.subtract_fee ||
                session.send_all_spendable_dd != input.send_all))) {
        // Keep the established error contract for accepted work. This read
        // selects a diagnostic only; it never reconstructs signing authority.
        bool accepted{false};
        if (!IsTerminal(session.state)) {
            for (const auto& attempt_id : session.attempt_ids) {
                ProviderAttempt attempt;
                if (!store.GetAttempt(attempt_id, attempt)) {
                    throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_ATTEMPT_DATABASE_READ");
                }
                accepted |= !attempt.accepted_client_manifest_id.IsNull() ||
                            attempt.client_manifest_accepted_at != 0;
            }
        }
        throw ApplicationError(ErrorKind::WALLET, accepted
            ? "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT" : "PAYMASTER_REQUEST_ID_CONFLICT");
    }
    return replay;
}

bool SelectCreatedClientPaymentInputs(
    CWallet& wallet, DigiDollarWallet& dd_wallet, const PaymentSession& session,
    const std::vector<COutPoint>& original_inputs, DDCents target, std::vector<COutPoint>& inputs,
    CAmount& total, std::vector<CAmount>* amounts, std::string& error)
{
    LOCK(wallet.cs_wallet);
    const auto fail = [&](const std::string& reason) {
        inputs.clear();
        total = 0;
        if (amounts) amounts->clear();
        error = reason;
        return false;
    };
    if (session.provider_side || session.state != SessionState::CREATED ||
        !session.user_inputs.empty() || !session.attempt_ids.empty() || original_inputs.empty()) {
        return fail("PAYMASTER_CLIENT_ORDER_INPUT_STATE");
    }
    for (const auto& input : original_inputs) {
        if (wallet.IsManuallyLockedCoin(input)) return fail("PAYMASTER_INPUT_LOCKED");
    }
    // A saved order constrains selection, never reservation authority. Ordinary
    // DD selection rechecks ownership, confirmation, spentness and reservations.
    if (!dd_wallet.SelectDDCoins(target.value, original_inputs, inputs, total,
                                 amounts, &error)) return false;
    if (session.send_all_spendable_dd && total != session.requested_amount.value)
        return fail("PAYMASTER_SWEEP_BALANCE_CHANGED");
    return true;
}

// Only a failed provider contact, before transaction authorization, reaches
// this helper. User cancellation, locked wallets and local connection limits
// must not produce negative provider history.
void RecordUnavailableClientProvider(PaymasterStore& store, const PaymentSession& session,
                                     const ProviderAttempt& attempt, int64_t now)
{
    if (session.provider_side || attempt.state != AttemptState::CANDIDATE ||
        !attempt.signed_quote.empty() || !attempt.user_signed_psbt.empty()) return;
    std::string error;
    if (!store.AbandonClientAttemptForFallback(session.request_id, attempt.attempt_id, now, error) ||
        !store.RecordProviderOutcome(attempt.attempt_id, ReliabilityOutcome::AVAILABILITY_TIMEOUT,
                                     now, std::nullopt, error)) {
        LogPrint(BCLog::WALLETDB, "Paymaster availability observation could not be saved: %s\n", error);
    }
}


namespace {
void ValidatePreferredClientOffer(
    const AutomaticPaymentParameters& input, PaymasterStore& store,
    const PaymentSession& session)
{
    if (!input.preferred_provider || IsTerminal(session.state) || session.attempt_ids.empty()) return;
    // The first attempt binds the initial public offer even when a later
    // attempt already owns an accepted signature or a final transaction.
    ProviderAttempt first_attempt;
    if (!store.GetAttempt(session.attempt_ids.front(), first_attempt)) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_DETAILS_UNAVAILABLE");
    }
    PaymentIntent first_intent;
    try {
        SpanReader stream{::PROTOCOL_VERSION, first_attempt.unsigned_intent};
        stream >> first_intent;
        if (!stream.empty()) throw std::ios_base::failure("Trailing intent data");
    } catch (const std::exception&) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_DETAILS_UNAVAILABLE");
    }
    if (first_attempt.provider_id != *input.preferred_provider ||
        first_intent.offer_id != *input.preferred_offer) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_REQUEST_ID_CONFLICT");
    }
}

void ValidateClientPaymentOptions(const ClientPaymentOptions& input)
{
    if (input.preferred_provider.has_value() != input.preferred_offer.has_value() ||
        (input.preferred_provider && (input.preferred_provider->IsNull() || input.preferred_offer->IsNull())))
        throw ApplicationError(ErrorKind::INVALID_INPUT, "preferred_provider_id and preferred_offer_id must be a non-null pair");
    if (!input.previous_session_id.IsNull() &&
        (input.signing_order != CollaborativeSigningOrder::PROVIDER_FIRST || !input.preferred_provider ||
         input.maximum_attempts != 1 || input.subtract_fee || input.send_all)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_INVALID_REPLACEMENT_ORDER");
    }
    if (input.batch_recipients.empty() && !CDigiDollarAddress{input.address}.IsValidForCurrentNetwork())
        throw ApplicationError(ErrorKind::INVALID_ADDRESS, "Invalid DigiDollar address for this network");
    if (!IsCanonicalRequestId(input.request_id))
        throw ApplicationError(ErrorKind::INVALID_INPUT, "request_id must be a canonical lowercase UUID");
    std::string relay_error;
    if (!CheckPaymentRelayProfile(input.privacy, input.signing_order, relay_error))
        throw ApplicationError(ErrorKind::INVALID_INPUT, relay_error);
    if ((input.mode != FeeMode::AUTO && input.mode != FeeMode::PAYMASTER) ||
        (input.selection != SelectionMode::LOWEST_TOTAL_COST && input.selection != SelectionMode::PRIVACY_WEIGHTED))
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_INVALID_CLIENT_OPTIONS");
    if (input.fee_cap < 0 || input.fee_cap > MAX_DD_OUTPUT_CENTS)
        throw ApplicationError(ErrorKind::INVALID_INPUT, "Paymaster amount or fee cap is out of range");
    if (input.maximum_attempts < 1 || input.maximum_attempts > 16 ||
        (input.privacy == PrivacyProfile::HIGH && input.maximum_attempts != 1))
        throw ApplicationError(ErrorKind::INVALID_INPUT, "maximum_provider_attempts must be 1..16 and exactly 1 for high privacy");
    if (input.send_all && !input.subtract_fee)
        throw ApplicationError(ErrorKind::INVALID_INPUT, "send_all_spendable_dd requires subtract_paymaster_fee_from_amount");
    const bool restricted = input.identity_key || input.descriptor || input.capability;
    const bool batch = !input.batch_recipients.empty();
    if (input.maximum_replacement_fee.value != 0 &&
        (Params().GetChainType() != ChainType::REGTEST || restricted ||
         input.signing_order != CollaborativeSigningOrder::PROVIDER_FIRST || input.mode != FeeMode::PAYMASTER ||
         !MoneyRange(input.maximum_replacement_fee.value) || input.maximum_replacement_fee.value <= MIN_PAYMASTER_TX_FEE ||
         (input.merchant_voucher && input.maximum_replacement_fee.value > input.merchant_voucher->maximum_network_fee.value))) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_REPLACEMENT_FEE_LIMIT");
    }
    if (input.canonical_batch && (!batch || !input.address.empty() || restricted ||
        input.subtract_fee || input.send_all || !IsCanonicalPaymentBatch(input.batch_recipients))) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_BATCH_OPTIONS");
    }
    if (batch && !input.canonical_batch &&
        (!input.address.empty() || restricted || !input.previous_session_id.IsNull() ||
         input.signing_order != CollaborativeSigningOrder::PROVIDER_FIRST || input.mode != FeeMode::PAYMASTER ||
         input.maximum_attempts != 1 || input.subtract_fee || input.send_all ||
         (!input.preferred_provider && !input.merchant_voucher) ||
         Params().GetChainType() != ChainType::REGTEST)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_BATCH_OPTIONS");
    }
    if (input.merchant_voucher.has_value() != !input.invoice_commitment.IsNull() ||
        (input.merchant_voucher && (restricted || input.signing_order != CollaborativeSigningOrder::PROVIDER_FIRST ||
            input.mode != FeeMode::PAYMASTER || input.maximum_attempts != 1 || input.subtract_fee || input.send_all ||
            batch != input.merchant_voucher->IsBatch() ||
            input.canonical_batch != (input.merchant_voucher->version == MerchantVoucher::CANONICAL_BATCH_VERSION) ||
            !input.previous_session_id.IsNull() || input.merchant_voucher->invoice_commitment != input.invoice_commitment))) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_MERCHANT_VOUCHER_OPTIONS");
    }
    if (restricted && input.signing_order == CollaborativeSigningOrder::PROVIDER_FIRST) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_INVALID_SIGNING_ORDER");
    }
    if (restricted && !(input.identity_key && input.descriptor && input.capability))
        throw ApplicationError(ErrorKind::INVALID_INPUT,
            "provider_identity_key, restricted_service_descriptor, and sponsorship_capability must be supplied together");
    if (restricted && input.maximum_attempts != 1)
        throw ApplicationError(ErrorKind::INVALID_INPUT, "Restricted sponsorship requires maximum_provider_attempts=1");
}

bool TryCommitClientCapacityProof(
    Manager& manager, PaymasterStore& store, const QuoteParameters& input,
    const PaymentSession& session, ProviderAttempt& attempt,
    const PaymasterCapacityRequest& capacity_request, ChainstateManager& chainman,
    int64_t now, std::string& error)
{
    const auto& provider_id = input.provider_id;
    const auto& request_id = input.request_id;
    PaymasterCapacityProof capacity_proof;
    bool capacity_ready{false};
    // Persist a simultaneously queued signed conflict before the
    // acceptance loop can discard either locally invalid proof.
    if (!DrainClientAttemptEquivocations(
            manager, store, session, attempt, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    auto proof_lease = manager.LeaseCapacityProofs(
        provider_id, attempt.client_nonce,
        MAX_DIRECT_INBOX_MESSAGES_PER_SESSION);
    const auto proofs = SelectCapacityProofMessages(
        proof_lease.Messages(), provider_id, request_id,
        session.session_id, attempt.client_nonce);
    bool capacity_equivocation{false};
    if (!PersistPendingCapacityEquivocationPair(
            store, attempt.attempt_id, proofs,
            capacity_equivocation, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    if (capacity_equivocation) {
        if (!AcknowledgeEquivocationMessages(
                manager, proofs, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        throw ApplicationError(ErrorKind::WALLET,
                           "PAYMASTER_CAPACITY_EQUIVOCATION");
    }
    std::string rejected_proof_error;
    for (const DirectMessage& direct : proofs) {
        const auto* received =
            std::get_if<PaymasterCapacityProof>(&direct.payload);
        if (!received) {
            if (!AcknowledgeRejectedDirectMessage(
                    manager, direct, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            rejected_proof_error =
                "PAYMASTER_INVALID_CAPACITY_PROOF";
            continue;
        }

        bool claim_equivocation{false};
        const std::vector<unsigned char> encoded_proof =
            SerializeCapacityProof(*received);
        if (!store.StageCapacityProofClaimCandidate(
                attempt.attempt_id, encoded_proof,
                direct.received_at, claim_equivocation, error)) {
            if (error !=
                "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE") {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            if (!AcknowledgeRejectedDirectMessage(
                    manager, direct, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            rejected_proof_error =
                "PAYMASTER_INVALID_CAPACITY_CLAIM_CANDIDATE";
            continue;
        }
        if (claim_equivocation) {
            if (!AcknowledgeEquivocationMessages(
                    manager, proofs, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            throw ApplicationError(ErrorKind::WALLET,
                               "PAYMASTER_CAPACITY_EQUIVOCATION");
        }
        if (!store.GetAttempt(attempt.attempt_id, attempt)) {
            throw ApplicationError(ErrorKind::WALLET,
                               "PAYMASTER_ATTEMPT_NOT_FOUND");
        }

        std::string proof_error;
        if (!ValidateCapacityProofAgainstChainstate(
                *received, capacity_request,
                attempt.provider_identity_key, chainman,
                now, proof_error)) {
            if (!AcknowledgeRejectedDirectMessage(
                    manager, direct, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            rejected_proof_error =
                proof_error.empty() ? "PAYMASTER_INVALID_CAPACITY_PROOF" : std::move(proof_error);
            continue;
        }
        capacity_proof = *received;
        ValidatedCapacitySnapshot snapshot;
        snapshot.snapshot_id = capacity_proof.snapshot_id;
        snapshot.resource_commitment =
            GetCapacityResourceCommitment(capacity_proof);
        snapshot.provider_id = capacity_proof.provider_id;
        snapshot.client_nonce = capacity_proof.client_nonce;
        snapshot.funding_model = capacity_proof.funding_model;
        snapshot.requires_carrier = capacity_proof.requires_carrier;
        snapshot.request_hash = Hash(attempt.capacity_request);
        snapshot.capacity_proof = SerializeCapacityProof(capacity_proof);
        snapshot.created_at = capacity_proof.created_at;
        snapshot.expires_at = capacity_proof.expires_at;
        snapshot.validated_at = now;
        if (!store.CommitValidatedCapacitySnapshot(
                request_id, attempt.attempt_id, snapshot, now, error) ||
            !store.GetAttempt(attempt.attempt_id, attempt)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        capacity_ready = true;
        break;
    }
    if (!capacity_ready && !rejected_proof_error.empty()) {
        throw ApplicationError(ErrorKind::INVALID_INPUT,
                           rejected_proof_error);
    }
    return capacity_ready;
}

bool TryCommitClientQuoteResponse(
    Manager& manager, CWallet& wallet, node::NodeContext& node, PaymasterStore& store,
    const QuoteParameters& input, const PaymentSession& session, ProviderAttempt& attempt,
    const PaymasterQuoteRequest& quote_request, const OfferCandidate& candidate,
    DDCents effective_fee_cap, const std::vector<DirectMessage>& responses,
    int64_t now, std::string& error)
{
    const auto& provider_id = input.provider_id;
    const auto& request_id = input.request_id;
    bool quote_received{false};
    bool quote_equivocation{false};
    if (!PersistPendingQuoteEquivocationPair(
            store, attempt.attempt_id, responses,
            quote_equivocation, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    if (quote_equivocation) {
        if (!AcknowledgeEquivocationMessages(
                manager, responses, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        throw ApplicationError(ErrorKind::WALLET,
                           "PAYMASTER_QUOTE_EQUIVOCATION");
    }
    std::string rejected_quote_error;
    std::optional<PaymasterQuoteResponse> staged;
    if (responses.empty() && !attempt.quote_response_claim_candidate.empty()) {
        PaymasterQuoteResponse response;
        if (!DeserializePaymasterBytes(attempt.quote_response_claim_candidate, "QUOTE", response, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        if (IsPaymasterAuthorizationCurrent(response.quote.expires_at, now)) staged = std::move(response);
    }
    for (size_t index = 0; index < responses.size() + (staged ? 1 : 0); ++index) {
        const DirectMessage* direct = index < responses.size() ? &responses[index] : nullptr;
        const auto* response = direct ? std::get_if<PaymasterQuoteResponse>(&direct->payload) : &*staged;
        if (!response) {
            if (!AcknowledgeRejectedDirectMessage(manager, *direct, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            rejected_quote_error = "PAYMASTER_INVALID_QUOTE_RESPONSE";
            continue;
        }
        if (direct) {
            bool claim_equivocation{false};
            if (!store.StageQuoteResponseClaimCandidate(attempt.attempt_id, SerializeQuoteResponse(*response),
                    direct->received_at, claim_equivocation, error)) {
                if (error != "PAYMASTER_INVALID_QUOTE_CLAIM_CANDIDATE" ||
                    !AcknowledgeRejectedDirectMessage(manager, *direct, error)) {
                    throw ApplicationError(ErrorKind::WALLET, error);
                }
                rejected_quote_error = "PAYMASTER_INVALID_QUOTE_CLAIM_CANDIDATE";
                continue;
            }
            if (claim_equivocation) {
                if (!AcknowledgeEquivocationMessages(manager, responses, error)) {
                    throw ApplicationError(ErrorKind::WALLET, error);
                }
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_QUOTE_EQUIVOCATION");
            }
            if (!store.GetAttempt(attempt.attempt_id, attempt)) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_ATTEMPT_NOT_FOUND");
            }
        }

        CollaborativePSBTTemplate trusted;
        ClientAuthorizationManifest client_manifest;
        std::string response_error;
        if (!ValidateQuoteResponseForRequest(*response, quote_request, candidate.terms, candidate.identity_key,
                effective_fee_cap, now, response_error)) {
            if (direct && !AcknowledgeRejectedDirectMessage(manager, *direct, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            if (direct) rejected_quote_error = response_error.empty() ? "PAYMASTER_INVALID_QUOTE_RESPONSE" : response_error;
            continue;
        }
        const bool capacity_matches = ValidateQuoteAgainstCapacitySnapshot(response->quote, attempt.capacity_snapshot,
                                                                           attempt.SigningOrder(), response_error);
        const bool template_matches = capacity_matches && BuildTrustedQuoteTemplate(wallet, quote_request.intent,
            response->quote, Params(), *node.chainman, trusted, response_error);
        const bool remote_conflict = (!capacity_matches && response_error == "PAYMASTER_CAPACITY_QUOTE_MISMATCH") ||
            (capacity_matches && !template_matches && response_error != "PAYMASTER_USER_PREVOUT_INVALID" &&
             response_error != "PAYMASTER_PREVOUT_MISMATCH");
        if (remote_conflict) {
            if (direct && !AcknowledgeRejectedDirectMessage(manager, *direct, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            if (direct) rejected_quote_error = response_error;
            continue;
        }
        if (!template_matches ||
            !BuildClientAuthorizationManifest(quote_request.intent, response->quote, attempt.capacity_snapshot, trusted,
                effective_fee_cap, session.requested_amount.value > 0 ? session.requested_amount : quote_request.intent.recipient_amount,
                session.subtract_paymaster_fee_from_amount, session.send_all_spendable_dd, client_manifest, response_error) ||
            !ValidateClientAuthorizationOwnership(wallet, client_manifest, response_error)) {
            throw ApplicationError(ErrorKind::WALLET,
                response_error.empty() ? "PAYMASTER_LOCAL_QUOTE_VALIDATION_PENDING" : response_error);
        }
        if (!ApplyState(attempt, AttemptState::QUOTED, StateRule::WORKFLOW)) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_INVALID_ATTEMPT_TRANSITION");
        }
        attempt.intent_hash = response->quote.intent_hash;
        attempt.quote_id = response->quote.quote_id;
        attempt.unsigned_txid = response->quote.unsigned_txid;
        attempt.template_commitment = response->quote.template_commitment;
        attempt.commit_key = GetPaymasterCommitKey(
            provider_id, attempt.client_nonce, attempt.intent_hash,
            attempt.quote_id, attempt.template_commitment);
        attempt.signed_quote = SerializeQuoteResponse(*response);
        attempt.client_manifest = std::move(client_manifest);
        attempt.unsigned_transaction = SerializeTransaction(response->quote.unsigned_transaction);
        attempt.unsigned_psbt = SerializePSBT(trusted.psbt);
        attempt.input_roles.clear();
        attempt.input_roles.reserve(trusted.input_roles.size());
        static_assert(static_cast<uint8_t>(InputRole::USER_DD) ==
                      static_cast<uint8_t>(ReservationRole::USER_DD));
        static_assert(static_cast<uint8_t>(InputRole::PROVIDER_DGB) ==
                      static_cast<uint8_t>(ReservationRole::PROVIDER_DGB));
        for (const InputRole role : trusted.input_roles) {
            attempt.input_roles.push_back(static_cast<ReservationRole>(role));
        }
        attempt.quote_expires_at = response->quote.expires_at;
        attempt.retry_until = response->quote.retry_until;
        attempt.updated_at = std::max(attempt.updated_at, now);
        if (!store.UpdateAttempt(request_id, attempt, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        quote_received = true;
        node.connman->ReleasePaymasterConnection(PaymentChannelKey(wallet, session, provider_id, attempt.SigningOrder()));
        if (!DrainClientAttemptEquivocations(
                manager, store, session, attempt,
                error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        break;
    }
    if (!quote_received && !rejected_quote_error.empty()) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, rejected_quote_error);
    }
    return quote_received;
}
} // namespace

ClientPaymentReplay SelectOrJoinClientPaymentOrder(CWallet& owner, DigiDollarWallet& dd,
    const AutomaticPaymentParameters& input, DDCents target, int64_t now,
    const std::vector<COutPoint>* preset_inputs)
{
    // Selection and the first immutable order binding form one local operation.
    // No transport, index wait or chain synchronization runs under this lock.
    LOCK(owner.cs_wallet);
    CWallet* const wallet = &owner;
    DigiDollarWallet* const dd_wallet = &dd;
    PaymasterStore store{owner};
    std::string error;
    std::vector<COutPoint> selected_inputs;
    std::vector<CAmount> selected_amounts;
    CAmount selected_total{0};
    bool inputs_ok{false};
    // Re-read after selection: another identical caller may have created or
    // reserved this order while the directory was inspected. Its original
    // input binding always wins over another free coin selection.
    const auto replay = LoadClientPaymentReplay(*wallet, store, input,
        DDCents{input.amount}, preset_inputs);
    if (replay && replay->session.state != SessionState::CREATED) return *replay;
    if (replay && replay->session.state == SessionState::CREATED) {
        inputs_ok = SelectCreatedClientPaymentInputs(*wallet, *dd_wallet, replay->session,
            replay->original_inputs, target, selected_inputs,
            selected_total, &selected_amounts, error);
    } else if (input.send_all) {
        const auto balance = dd_wallet->GetDDBalanceSummary();
        if (!balance.availability_known) {
            error = "PAYMASTER_DD_AVAILABILITY_UNKNOWN";
        } else if (balance.spendable != input.amount) {
            error = "PAYMASTER_SWEEP_BALANCE_CHANGED";
        } else if (preset_inputs) {
            inputs_ok = dd_wallet->SelectDDCoins(
                target.value, *preset_inputs, selected_inputs,
                selected_total, &selected_amounts, &error);
            if (inputs_ok && selected_total != input.amount) {
                inputs_ok = false;
                error = "PAYMASTER_SWEEP_BALANCE_CHANGED";
            }
        } else {
            inputs_ok = dd_wallet->SelectAllSpendableDDCoins(
                input.amount, selected_inputs, selected_total, &selected_amounts,
                error);
        }
    } else if (preset_inputs) {
        inputs_ok = dd_wallet->SelectDDCoins(target.value, *preset_inputs,
                                             selected_inputs, selected_total,
                                             &selected_amounts, &error);
    } else {
        inputs_ok = dd_wallet->SelectDDCoins(target.value, selected_inputs,
                                             selected_total, &selected_amounts, &error);
        if (inputs_ok && !input.previous_session_id.IsNull()) {
            PaymentSession previous;
            if (!store.GetSessionBySessionId(input.previous_session_id, previous)) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_REPLACEMENT_REQUIRES_CLOSED_ORDER_AND_NEW_PROVIDER");
            }
            const auto reused = std::find_first_of(selected_inputs.begin(), selected_inputs.end(),
                                                   previous.user_inputs.begin(), previous.user_inputs.end());
            if (reused == selected_inputs.end()) {
                for (const COutPoint& old_input : previous.user_inputs) {
                    const CAmount value = dd_wallet->GetDDFromUTXO(old_input);
                    std::vector<COutPoint> preferred;
                    CAmount total{0};
                    if (!dd_wallet->SelectDDCoins(value, {old_input}, preferred, total)) continue;
                    // A lower fee can turn an exact old input into sub-minimum
                    // change. Validate the real target before claiming the one
                    // successor, keeping the ordinary selection as a fallback.
                    std::vector<COutPoint> validated;
                    CAmount remaining = target.value - total;
                    for (size_t i{0};; ++i) {
                        if (remaining <= 0 && dd_wallet->SelectDDCoins(target.value, preferred, validated, total)) break;
                        if (i == selected_inputs.size() || preferred.size() == MAX_PAYMENT_INTENT_INPUTS) break;
                        preferred.push_back(selected_inputs[i]);
                        remaining = std::max<CAmount>(0, remaining) - selected_amounts[i];
                    }
                    if (validated.empty()) continue;
                    selected_inputs = std::move(validated);
                    break;
                }
            }
        }
    }
    if (!inputs_ok) {
        // Preserve the upstream selection reason and give GUI/CLI clients a
        // stable category. Session existence still requires a separate lookup.
        throw ApplicationError(ErrorKind::INSUFFICIENT_FUNDS,
                           "PAYMASTER_DD_INPUT_SELECTION_FAILED: " +
                               (error.empty() ? "Insufficient confirmed DigiDollar inputs" : error));
    }
    if (replay) return *replay;
    const auto order = BuildClientPaymentOrder(input, DDCents{input.amount}, selected_inputs);
    PaymentSession session;
    const auto created = store.CreateOrJoinSession(input.request_id,
        CanonicalClientRequestHash(input, DDCents{input.amount}, selected_inputs), input.mode,
        now, session, error, order ? &*order : nullptr);
    if (created == CreatePaymasterSessionResult::CONFLICT || created == CreatePaymasterSessionResult::DATABASE_ERROR)
        throw ApplicationError(ErrorKind::WALLET, error);
    if (!order && !store.BindClientPaymentOrder(input.request_id, DDCents{input.amount},
            input.subtract_fee, input.send_all, error))
        throw ApplicationError(ErrorKind::WALLET, error);
    return {std::move(session), std::move(selected_inputs)};
}


namespace {
// Call-local phase state. Only PaymasterStore grants or changes durable authority.
struct ClientQuoteOperation {
    WalletContext& context;
    CWallet& wallet;
    const QuoteParameters& input;
    PaymasterStore store{wallet};
    int64_t now{0};
    std::string error;
    CScript recipient_script;
    std::optional<XOnlyPubKey> restricted_identity_key;
    std::optional<RestrictedServiceDescriptor> restricted_descriptor;
    std::optional<SponsorshipCapability> restricted_capability;
    PaymentSession durable_session;
    bool have_durable_session{false};
    uint256 canonical_request_hash;
    DDCents effective_fee_cap;
    OfferCandidate candidate;
    PaymentSession session;
    ProviderAttempt attempt;
    PaymentIntent intent;
    // Keep the connection/permit alive across every preparation phase.
    std::shared_ptr<DirectLease> reservation_lease;
    node::NodeContext* node{nullptr};
    bool queued{false};
    bool connection_pending{false};
    bool automatic_selection{false};
};

struct ClientQuoteRequest {
    PaymasterQuoteRequest request;
    std::vector<unsigned char> bytes;
};

struct AutomaticPaymentOperation {
    WalletContext& context;
    CWallet& wallet;
    const AutomaticPaymentParameters& input;
    const std::vector<COutPoint>* preset_inputs;
    PaymasterStore store{wallet};
    int64_t now{0};
    std::string error;
    std::optional<XOnlyPubKey> restricted_identity_key;
    std::optional<RestrictedServiceDescriptor> restricted_descriptor;
    std::optional<SponsorshipCapability> restricted_capability;
    OfferCandidate restricted_candidate;
    DDCents effective_fee_cap;
    std::optional<CAmount> required_change_fee;
    std::optional<std::pair<PaymasterId, uint256>> persisted_selection;
    std::optional<std::vector<COutPoint>> persisted_inputs;
    std::set<PaymasterId> attempted_providers;
    std::optional<uint256> active_attempt_id;
    PaymentSession persisted_session;
    bool have_persisted_session{false};
    std::optional<OfferCandidate> selected;
};

void ValidateClientQuotePreparation(ClientQuoteOperation& operation)
{
    const auto& input = operation.input;
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    ValidateClientPaymentOptions(input);
    if (input.payment < 100 || input.payment > MAX_DD_OUTPUT_CENTS ||
        input.requested_amount < 100 || input.requested_amount > MAX_DD_OUTPUT_CENTS) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "Paymaster amount or fee cap is out of range");
    }
    if ((!input.subtract_fee && input.requested_amount != input.payment) ||
        (input.subtract_fee && input.requested_amount < input.payment)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_INVALID_CLIENT_PAYMENT_ORDER");
    }
    if (input.merchant_voucher && input.merchant_voucher->provider_id != input.provider_id) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_MERCHANT_VOUCHER_ISSUER");
    }
    if (!input.batch_recipients.empty()) {
        std::string error;
        const auto total = ValidatePaymentBatch(input.batch_recipients, Params(), error);
        if (!total || total->value != input.payment ||
            (input.preferred_provider && input.preferred_provider != input.provider_id) ||
            (input.preferred_offer && input.preferred_offer != input.offer_id)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT, error.empty() ? "PAYMASTER_BATCH_OPTIONS" : error);
        }
    }
    LoadClientPaymentReplay(*wallet, operation.store, input, DDCents{input.requested_amount}, &input.inputs);
    std::string readiness_error;
    if (!CheckPaymasterClientReadiness(*wallet, context, readiness_error))
        throw ApplicationError(ErrorKind::GENERAL, readiness_error);
    if (!CheckPaymasterPrivacyReadiness(input.privacy, context, readiness_error))
        throw ApplicationError(ErrorKind::GENERAL, readiness_error);
    if (input.batch_recipients.empty()) {
        operation.recipient_script = GetScriptForDestination(CDigiDollarAddress{input.address}.GetDigiDollarDestination());
    }
    operation.now = GetTime();
}

std::optional<PaymentResult> TryResumeClientQuoteAuthorization(ClientQuoteOperation& operation)
{
    const auto& input = operation.input;
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    auto& error = operation.error;
    const auto& provider_id = operation.input.provider_id;
    const auto& request_id = operation.input.request_id;
    const auto& payment = operation.input.payment;
    const auto& requested_amount = operation.input.requested_amount;
    const auto& fee_cap = operation.input.fee_cap;
    const auto& requested_inputs = operation.input.inputs;
    const auto& requested_mode = operation.input.mode;
    const auto& privacy = operation.input.privacy;
    const auto& selection = operation.input.selection;
    const auto& subtract_fee = operation.input.subtract_fee;
    const auto& send_all = operation.input.send_all;
    const auto& requested_offer = operation.input.offer_id;
    auto& recipient_script = operation.recipient_script;
    auto& durable_session = operation.durable_session;
    auto& have_durable_session = operation.have_durable_session;
    const auto replay = LoadClientPaymentReplay(*wallet, store, input, DDCents{requested_amount}, &requested_inputs);
    have_durable_session = replay.has_value();
    if (replay) durable_session = replay->session;
    if (have_durable_session && !IsTerminal(durable_session.state)) {
        ProviderAttempt durable_attempt;
        PaymentIntent durable_intent;
        PaymasterQuote durable_quote;
        if (FindDurableClientAuthorizationAttempt(
                *wallet, store, durable_session, GetTime(), durable_attempt,
                durable_intent, durable_quote, error)) {
            paymaster_app::ClientOrderRequest replayed;
            replayed.request_id = request_id;
            replayed.mode = requested_mode;
            replayed.privacy = privacy;
            replayed.selection = selection;
            replayed.recipient_script = recipient_script;
            replayed.batch_recipients = input.batch_recipients;
            replayed.requested_amount = requested_amount;
            replayed.recipient_payment = payment;
            replayed.subtract_fee = subtract_fee;
            replayed.send_all = send_all;
            replayed.fee_cap = fee_cap;
            replayed.inputs = requested_inputs;
            replayed.provider_id = provider_id;
            replayed.offer_id = requested_offer;
            if (!paymaster_app::ClientOrderMatchesRequest(durable_session, durable_attempt,
                                                          durable_intent, durable_quote, replayed)) {
                throw ApplicationError(
                    ErrorKind::WALLET,
                    "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT");
            }
            if (!DrainClientSessionEquivocations(
                    *context.paymaster, store, durable_session,
                    error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            return CaptureClientPaymentOutcome(*wallet, request_id);
        }
        if (!error.empty()) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        if (!DrainClientSessionEquivocations(
                *context.paymaster, store, durable_session, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
    }
    return std::nullopt;
}

void PrepareClientQuoteSponsorship(ClientQuoteOperation& operation)
{
    const auto& input = operation.input;
    CWallet* const wallet = &operation.wallet;
    auto& error = operation.error;
    const auto& provider_id = operation.input.provider_id;
    const auto& payment = operation.input.payment;
    const auto& privacy = operation.input.privacy;
    const auto& requested_offer = operation.input.offer_id;
    const bool restricted = operation.input.identity_key || operation.input.descriptor || operation.input.capability;
    auto& recipient_script = operation.recipient_script;
    auto& restricted_identity_key = operation.restricted_identity_key;
    auto& restricted_descriptor = operation.restricted_descriptor;
    auto& restricted_capability = operation.restricted_capability;
    auto& node = operation.node;
    // Existing durable authorizations above retain their exact recovery
    // path. A new request must respect current feature availability.
    if (restricted && !CheckNewSponsorshipScope(SponsorshipScope::RESTRICTED, error)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, error);
    }
    if (restricted) {
        const std::vector<unsigned char> key_bytes =
            *input.identity_key;
        if (key_bytes.size() != 32) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               "provider_identity_key must be exactly 32 bytes");
        }
        restricted_identity_key.emplace(MakeUCharSpan(key_bytes));
        RestrictedServiceDescriptor descriptor;
        SponsorshipCapability capability;
        if (!restricted_identity_key->IsFullyValid() ||
            !DeserializePaymasterBytes(*input.descriptor,
                                     "RESTRICTED_DESCRIPTOR", descriptor, error) ||
            !DeserializePaymasterBytes(*input.capability,
                                     "SPONSORSHIP_CAPABILITY", capability, error)) {
            throw ApplicationError(ErrorKind::DESERIALIZATION,
                               error.empty() ? "PAYMASTER_INVALID_RESTRICTED_IDENTITY" : error);
        }
        if (provider_id != descriptor.provider_id ||
            (requested_offer && *requested_offer != descriptor.offer_id) ||
            !ValidateRestrictedServiceDescriptor(descriptor, *restricted_identity_key,
                                                 Params().GenesisBlock().GetHash(), GetTime(), error,
                                                 Params().GetChainType() == ChainType::REGTEST) ||
            !ValidateSponsorshipCapability(capability, descriptor, recipient_script,
                                           DDCents{payment}, capability.payment_request_nonce,
                                           Params().GenesisBlock().GetHash(), GetTime(), error)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               error.empty() ? "PAYMASTER_RESTRICTED_BINDING_MISMATCH" : error);
        }
        node::NodeContext* node = wallet->chain().context();
        if (!node || !node->chainman ||
            !ValidateRestrictedAdmissionProofs(descriptor, *restricted_identity_key,
                                               *node->chainman, error)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               error.empty() ? "PAYMASTER_RESTRICTED_ADMISSION_UNAVAILABLE" : error);
        }
        if (!IsEndpointAllowedForPrivacyProfile(descriptor.p2p_endpoint, privacy,
                                               Params().GetChainType() == ChainType::REGTEST)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               privacy == PrivacyProfile::HIGH ? "High privacy requires an onion restricted provider" :
                                                                 "PAYMASTER_ENDPOINT_INVALID");
        }
        restricted_descriptor = std::move(descriptor);
        restricted_capability = std::move(capability);
    }
}

OfferCandidate SelectMerchantInvoiceOffer(Manager& manager, const ClientPaymentOptions& input,
                                          const CScript& recipient_script, DDCents payment,
                                          DDCents effective_fee_cap, int64_t now)
{
    const auto& voucher = *input.merchant_voucher;
    const auto announcements = manager.GetDirectory().List(now);
    const auto announcement = std::find_if(announcements.begin(), announcements.end(), [&](const Announcement& entry) {
        return GetPaymasterId(entry.identity_key) == voucher.provider_id;
    });
    if (announcement == announcements.end()) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_MERCHANT_VOUCHER_UNAVAILABLE");
    }
    std::string error;
    const bool allow_local = Params().GetChainType() == ChainType::REGTEST;
    const auto batch_commitment = input.batch_recipients.empty() ? uint256{} : GetMerchantBatchCommitment(input.batch_recipients);
    const auto offer = BuildMerchantVoucherOffer(*announcement, voucher, Params().GenesisBlock().GetHash(),
        input.invoice_commitment, recipient_script, payment, now, error, allow_local, batch_commitment);
    if (!offer || !IsEndpointAllowedForPrivacyProfile(offer->endpoint, input.privacy, allow_local)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, error.empty() ? "PAYMASTER_MERCHANT_VOUCHER_UNAVAILABLE" : error);
    }
    // The issuer's voucher ceiling is independent of the client's order
    // limit. A quote would already bind this single-use voucher to the order.
    if (offer->service_fee.value > effective_fee_cap.value) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_CLIENT_FEE_LIMIT_EXCEEDED");
    }
    return *offer;
}

std::optional<PaymentResult> SelectClientQuoteOffer(ClientQuoteOperation& operation)
{
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& provider_id = operation.input.provider_id;
    const auto& request_id = operation.input.request_id;
    const auto& payment = operation.input.payment;
    const auto& requested_amount = operation.input.requested_amount;
    const auto& fee_cap = operation.input.fee_cap;
    const auto& requested_inputs = operation.input.inputs;
    const auto& requested_mode = operation.input.mode;
    const auto& privacy = operation.input.privacy;
    const auto& subtract_fee = operation.input.subtract_fee;
    const auto& requested_offer = operation.input.offer_id;
    const bool restricted = operation.input.identity_key || operation.input.descriptor || operation.input.capability;
    auto& recipient_script = operation.recipient_script;
    auto& restricted_identity_key = operation.restricted_identity_key;
    auto& restricted_descriptor = operation.restricted_descriptor;
    auto& durable_session = operation.durable_session;
    auto& have_durable_session = operation.have_durable_session;
    auto& canonical_request_hash = operation.canonical_request_hash;
    auto& effective_fee_cap = operation.effective_fee_cap;
    auto& candidate = operation.candidate;
    // Resolve an exact terminal retry from local durable authority
    // before consulting the live directory. The provider resources
    // used by the completed transaction are expected to be spent, so
    // requiring a fresh announcement/capacity check here would make
    // the idempotent tombstone dependent on remote state. All fields
    // which define the local order are still committed below; a hash
    // mismatch remains a hard conflict in CreateOrJoinSession().
    canonical_request_hash = CanonicalClientRequestHash(operation.input,
        DDCents{subtract_fee ? requested_amount : payment}, requested_inputs);
    if (have_durable_session && IsTerminal(durable_session.state)) {
        if (durable_session.canonical_request_hash !=
                canonical_request_hash ||
            durable_session.fee_mode_requested != requested_mode) {
            throw ApplicationError(ErrorKind::WALLET,
                               "PAYMASTER_REQUEST_ID_CONFLICT");
        }
        if (!DrainClientSessionEquivocations(
                *context.paymaster, store, durable_session, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        return CaptureSessionPayment(durable_session, &store);
    }

    effective_fee_cap =
        EffectiveClientServiceFeeCap(*wallet, DDCents{fee_cap}, error);
    if (effective_fee_cap.value < 0) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    std::vector<PaymasterReliabilityRecord> records;
    if (!store.ListProviderReliability(records)) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_REPUTATION_DATABASE_READ");
    }
    std::map<PaymasterId, PaymasterReliabilityRecord> reputation;
    for (auto& record : records)
        reputation.emplace(record.provider_id, std::move(record));
    if (operation.input.merchant_voucher) {
        candidate = SelectMerchantInvoiceOffer(*context.paymaster, operation.input, recipient_script,
                                               DDCents{payment}, effective_fee_cap, now);
        if (requested_offer && candidate.terms.offer_id != *requested_offer) {
            throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_MERCHANT_VOUCHER_UNAVAILABLE");
        }
    } else if (restricted) {
        const auto& descriptor = *restricted_descriptor;
        candidate.provider_id = descriptor.provider_id;
        candidate.identity_key = *restricted_identity_key;
        candidate.display_name = descriptor.sponsor_display_name;
        candidate.endpoint = descriptor.p2p_endpoint;
        candidate.announcement_sequence = descriptor.admission_sequence;
        candidate.announcement_expires_at = descriptor.expires_at;
        candidate.terms = OfferTerms{descriptor.offer_id, descriptor.policy_hash,
                                     FundingModel::SPONSORED,
                                     SponsorshipScope::RESTRICTED, 0,
                                     DDCents{payment}, DDCents{payment}};
        candidate.payment = DDCents{payment};
        candidate.service_fee = DDCents{0};
        candidate.user_total = DDCents{payment};
    } else {
        const auto funding = operation.input.batch_recipients.empty() || operation.input.canonical_batch
            ? FUNDING_MODEL_ALL : FUNDING_MODEL_SPONSORED;
        const auto candidates = BuildOfferCandidates(
            context.paymaster->GetDirectory().List(now), DDCents{payment}, funding,
            effective_fee_cap, reputation, now, error, Params().GetChainType() == ChainType::REGTEST);
        if (!error.empty()) throw ApplicationError(ErrorKind::INVALID_INPUT, error);
        const auto candidate_it = std::find_if(candidates.begin(), candidates.end(),
                                               [&](const OfferCandidate& entry) {
                                                   return entry.provider_id == provider_id &&
                                                          (!operation.input.canonical_batch || context.paymaster->GetDirectory().SupportsCanonicalBatch(entry.provider_id, now)) &&
                                                          (operation.input.signing_order != CollaborativeSigningOrder::PROVIDER_FIRST ||
                                                           context.paymaster->GetDirectory().SupportsProviderFirst(entry.provider_id, now)) &&
                                                          IsEndpointAllowedForPrivacyProfile(entry.endpoint, privacy, Params().GetChainType() == ChainType::REGTEST) &&
                                                          (!requested_offer || entry.terms.offer_id == *requested_offer);
                                               });
        if (candidate_it == candidates.end()) {
            throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_REQUESTED_OFFER_UNAVAILABLE");
        }
        candidate = *candidate_it;
    }
    if ((subtract_fee &&
         candidate.user_total != DDCents{requested_amount}) ||
        (!subtract_fee && candidate.payment != DDCents{requested_amount})) {
        throw ApplicationError(ErrorKind::INVALID_INPUT,
                           "PAYMASTER_NO_EXACT_GROSS_OFFER");
    }
    return std::nullopt;
}

std::optional<PaymentResult> JoinClientQuoteSession(ClientQuoteOperation& operation)
{
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& request_id = operation.input.request_id;
    const auto& requested_amount = operation.input.requested_amount;
    const auto& requested_mode = operation.input.mode;
    const auto& subtract_fee = operation.input.subtract_fee;
    const auto& send_all = operation.input.send_all;
    auto& canonical_request_hash = operation.canonical_request_hash;
    auto& candidate = operation.candidate;
    auto& session = operation.session;
    if (!CheckPaymasterClientServiceFee(*wallet, candidate.payment, candidate.service_fee, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    auto order = BuildClientPaymentOrder(operation.input, DDCents{requested_amount}, operation.input.inputs);
    if (order && operation.input.merchant_voucher) {
        order->preferred_provider = candidate.provider_id;
        order->preferred_offer = candidate.terms.offer_id;
    }
    const auto create_result = store.CreateOrJoinSession(
        request_id, canonical_request_hash, requested_mode, now, session, error,
        order ? &*order : nullptr);
    if (create_result == CreatePaymasterSessionResult::CONFLICT ||
        create_result == CreatePaymasterSessionResult::DATABASE_ERROR) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    if (create_result == CreatePaymasterSessionResult::FINAL_TOMBSTONE) {
        if (!DrainClientSessionEquivocations(
                *context.paymaster, store, session, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        return CaptureSessionPayment(session, &store);
    }
    if (!order && !store.BindClientPaymentOrder(
            request_id, DDCents{requested_amount}, subtract_fee,
            send_all, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    session.requested_amount = DDCents{requested_amount};
    session.subtract_paymaster_fee_from_amount = subtract_fee;
    session.send_all_spendable_dd = send_all;
    return std::nullopt;
}

PaymentResult CaptureJoinedClientQuote(CWallet& wallet, const PaymentSession& session)
{
    auto result = CaptureClientPaymentOutcome(wallet, session.request_id);
    result.capacity_pending = !result.capacity_snapshot_id.has_value();
    result.queued = false;
    return result;
}

std::optional<PaymentResult> PrepareClientQuoteAttempt(ClientQuoteOperation& operation)
{
    const auto& input = operation.input;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& provider_id = operation.input.provider_id;
    const auto& request_id = operation.input.request_id;
    const auto& requested_inputs = operation.input.inputs;
    const auto& requested_mode = operation.input.mode;
    const auto& privacy = operation.input.privacy;
    const auto& selection = operation.input.selection;
    const auto& maximum_attempts = operation.input.maximum_attempts;
    const bool restricted = operation.input.identity_key || operation.input.descriptor || operation.input.capability;
    auto& recipient_script = operation.recipient_script;
    auto& restricted_capability = operation.restricted_capability;
    auto& canonical_request_hash = operation.canonical_request_hash;
    auto& candidate = operation.candidate;
    auto& session = operation.session;
    auto& attempt = operation.attempt;
    auto& intent = operation.intent;
    auto& reservation_lease = operation.reservation_lease;
    bool resume_attempt{false};
    std::optional<PaymentResult> joined;
    const auto load_current_attempt = [&] {
        if (!FindClientSession(request_id, store, session))
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_NOT_FOUND");
        if (IsTerminal(session.state)) {
            joined = CaptureSessionPayment(session, &store);
            return;
        }
        for (auto it = session.attempt_ids.rbegin(); it != session.attempt_ids.rend(); ++it) {
            ProviderAttempt existing;
            if (!store.GetAttempt(*it, existing) || existing.unsigned_intent.empty()) {
                throw ApplicationError(ErrorKind::WALLET,
                                   "PAYMASTER_PERSISTED_INTENT_CORRUPT");
            }
            PaymentIntent existing_intent;
            try {
                SpanReader stream{::PROTOCOL_VERSION, existing.unsigned_intent};
                stream >> existing_intent;
                if (!stream.empty()) throw std::ios_base::failure("trailing intent data");
            } catch (const std::ios_base::failure&) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_PERSISTED_INTENT_CORRUPT");
            }
            if (existing.state != AttemptState::REJECTED &&
                existing.state != AttemptState::QUOTE_EXPIRED) {
                if (existing.SigningOrder() != input.signing_order ||
                    !PaymentIntentMatchesSigningOrder(existing_intent, input.signing_order) ||
                    existing_intent.canonical_request_hash != canonical_request_hash ||
                    existing_intent.requested_fee_mode != requested_mode ||
                    existing_intent.privacy_profile != privacy ||
                    existing_intent.selection_mode != selection ||
                    existing.privacy_profile != privacy) {
                    throw ApplicationError(
                        ErrorKind::WALLET,
                        "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT");
                }
                if (existing.provider_id != provider_id || existing_intent.offer_id != candidate.terms.offer_id) {
                    if (!operation.automatic_selection)
                        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_INPUT_CONFLICT");
                    joined = CaptureJoinedClientQuote(*wallet, session);
                    return;
                }
                if (!existing.user_signed_psbt.empty() || !existing.final_transaction.empty() ||
                    !session.final_txid.IsNull()) {
                    joined = CaptureJoinedClientQuote(*wallet, session);
                    return;
                }
                attempt = std::move(existing);
                intent = std::move(existing_intent);
                resume_attempt = true;
                break;
            }
        }
        // Check a successor before opening transport and again after the
        // asynchronous acquisition. A concurrent caller may have closed the
        // last attempt in the meantime. An exact live retry needs no new slot.
        if (!resume_attempt && !session.attempt_ids.empty()) {
            if (session.state != SessionState::INPUTS_RESERVED) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_FALLBACK_REQUIRES_EXPLICIT_ABANDON");
            }
            if (session.attempt_ids.size() >= static_cast<size_t>(maximum_attempts)) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_MAXIMUM_PROVIDER_ATTEMPTS_REACHED");
            }
            const auto order = LoadClientPaymentOrder(store, session, error);
            if (!order || !CanSelectAnotherProvider(*order, session, now)) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_CLIENT_SELECTION_REVIEW_REQUIRED");
            }
        }
    };
    {
        LOCK(wallet->cs_wallet);
        load_current_attempt();
    }
    if (joined) return joined;
    if (input.retry_transport) {
        if (const auto* node = wallet->chain().context(); node && node->connman) {
            node->connman->RetryPaymasterConnection(PaymentChannelKey(*wallet, session, provider_id, input.signing_order));
        }
    }
    if (!resume_attempt) {
        if (!candidate.HasPreparationWindow(now)) {
            throw ApplicationError(ErrorKind::WALLET,
                               "PAYMASTER_ANNOUNCEMENT_EXPIRING");
        }
        auto* transport_node = wallet->chain().context();
        if (!transport_node || !transport_node->connman) throw ApplicationError(ErrorKind::INTERNAL, "Node context unavailable");
        const auto transport = transport_node->connman->RequestPaymasterConnection(
            PaymentChannelKey(*wallet, session, provider_id, input.signing_order), candidate.endpoint, privacy == PrivacyProfile::HIGH);
        // Another caller can finish preparation while transport is acquired.
        // Re-read and join before selecting inputs, allocating change or nonce.
        LOCK(wallet->cs_wallet);
        load_current_attempt();
        if (joined) return joined;
        if (resume_attempt) return std::nullopt;
        if (transport.state != DirectState::READY || !transport.lease) {
            if (!transport.Pending()) throw ApplicationError(ErrorKind::NODE_CAPACITY, PaymasterTransportError(transport.state));
            PaymentResult result = CaptureSessionPayment(session);
            result.transport = CapturePaymasterTransport(*transport_node->connman, transport.state);
            result.queued = false;
            result.connection_pending = true;
            result.capacity_pending = true;
            return result;
        }
        reservation_lease = transport.lease;
        DigiDollarWallet* dd_wallet = wallet->GetDDWallet();
        if (!dd_wallet) throw ApplicationError(ErrorKind::WALLET, "DigiDollar wallet not initialized");
        std::vector<COutPoint> selected_inputs;
        std::vector<CAmount> selected_amounts;
        CAmount selected_total{0};
        if (!session.attempt_ids.empty()) {
            if (requested_inputs != session.user_inputs) {
                throw ApplicationError(ErrorKind::WALLET,
                                   "PAYMASTER_FALLBACK_INPUT_CONFLICT");
            }
            selected_inputs = session.user_inputs;
            for (const COutPoint& outpoint : selected_inputs) {
                const CAmount input_amount = dd_wallet->GetDDFromUTXO(outpoint);
                if (input_amount <= 0 ||
                    input_amount > std::numeric_limits<CAmount>::max() - selected_total) {
                    throw ApplicationError(ErrorKind::WALLET,
                                       "PAYMASTER_RESERVED_INPUT_UNAVAILABLE");
                }
                selected_amounts.push_back(input_amount);
                selected_total += input_amount;
            }
            if (selected_total < candidate.user_total.value) {
                throw ApplicationError(ErrorKind::INSUFFICIENT_FUNDS,
                                   "PAYMASTER_FALLBACK_FEE_EXCEEDS_RESERVED_INPUTS");
            }
        } else if (!dd_wallet->SelectDDCoins(candidate.user_total.value, requested_inputs,
                                             selected_inputs, selected_total,
                                             &selected_amounts, &error)) {
            throw ApplicationError(ErrorKind::INSUFFICIENT_FUNDS, error);
        }
        CScript change_script;
        if (selected_total > candidate.user_total.value) {
            const auto change = wallet->GetNewDestination(OutputType::BECH32M,
                                                          "Paymaster DD change");
            if (!change) throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_CHANGE_UNAVAILABLE");
            change_script = GetScriptForDestination(*change);
        }
        PaymentIntentParameters parameters;
        parameters.genesis_hash = Params().GenesisBlock().GetHash();
        parameters.request_id = request_id;
        parameters.session_id = session.session_id;
        parameters.canonical_request_hash = canonical_request_hash;
        parameters.requested_fee_mode = requested_mode;
        parameters.privacy_profile = privacy;
        parameters.selection_mode = selection;
        if (restricted) {
            parameters.client_nonce = restricted_capability->payment_request_nonce;
            parameters.sponsorship_authorization_hash =
                GetSponsorshipCapabilityHash(*restricted_capability);
        } else {
            do {
                parameters.client_nonce = GetRandHash();
            } while (parameters.client_nonce.IsNull());
        }
        if (input.merchant_voucher) {
            parameters.sponsorship_authorization_hash = GetMerchantVoucherSignatureHash(*input.merchant_voucher);
            parameters.merchant_voucher = true;
        }
        parameters.user_dd_inputs = selected_inputs;
        parameters.recipient_script = recipient_script;
        parameters.canonical_batch = input.canonical_batch;
        parameters.batch_recipients = input.batch_recipients;
        parameters.maximum_replacement_fee = input.maximum_replacement_fee;
        parameters.user_dd_change_script = change_script;
        parameters.expires_at = std::min(
            SaturatingAddSeconds(now, DEFAULT_QUOTE_TTL_SECONDS),
            candidate.announcement_expires_at);
        auto unsigned_intent = BuildUnsignedPaymentIntent(candidate, parameters, now, input.signing_order, error);
        if (!unsigned_intent) throw ApplicationError(ErrorKind::WALLET, error);
        intent = std::move(*unsigned_intent);
        if (input.signing_order == CollaborativeSigningOrder::PROVIDER_FIRST) attempt.version = ProviderAttempt::PROVIDER_FIRST_VERSION;
        do {
            attempt.attempt_id = GetRandHash();
        } while (attempt.attempt_id.IsNull());
        attempt.provider_id = provider_id;
        attempt.provider_identity_key = candidate.identity_key;
        attempt.provider_endpoint = candidate.endpoint.ToStringAddrPort();
        attempt.privacy_profile = privacy;
        attempt.client_nonce = intent.client_nonce;
        attempt.sponsorship_capability_hash = intent.sponsorship_authorization_hash;
        attempt.unsigned_intent = SerializePaymentIntent(intent);
        attempt.created_at = attempt.updated_at = now;
        if (!store.PreparePaymentIntent(request_id, attempt, now, error) ||
            !FindClientSession(request_id, store, session)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
    }
    return std::nullopt;
}

std::optional<PaymentResult> AdvanceClientQuoteCapacity(ClientQuoteOperation& operation)
{
    const auto& input = operation.input;
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& provider_id = operation.input.provider_id;
    const auto& request_id = operation.input.request_id;
    const auto& privacy = operation.input.privacy;
    auto& candidate = operation.candidate;
    auto& session = operation.session;
    auto& attempt = operation.attempt;
    auto& intent = operation.intent;
    auto& node = operation.node;
    node = wallet->chain().context();
    if (!node || !node->connman || !node->chainman) {
        throw ApplicationError(ErrorKind::INTERNAL, "Node context unavailable");
    }
    PaymasterCapacityRequest capacity_request;
    {
        LOCK(wallet->cs_wallet);
        if (!FindClientSession(request_id, store, session) || !store.GetAttempt(attempt.attempt_id, attempt))
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_ATTEMPT_DATABASE_READ");
        if (IsTerminal(session.state)) return CaptureSessionPayment(session, &store);
        if (attempt.capacity_request.empty()) {
            if (attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST) {
                capacity_request.version = PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION;
            }
            capacity_request.genesis_hash = Params().GenesisBlock().GetHash();
            capacity_request.provider_id = provider_id;
            capacity_request.request_id = request_id;
            capacity_request.session_id = session.session_id;
            capacity_request.client_nonce = attempt.client_nonce;
            capacity_request.funding_model = intent.funding_model;
            capacity_request.requires_carrier =
                intent.funding_model == FundingModel::USER_PAID &&
                candidate.service_fee.value > 0 &&
                candidate.service_fee.value < 100;
            capacity_request.requested_slots = 1;
            capacity_request.created_at = now;
            capacity_request.expires_at = std::min(
                intent.expires_at,
                SaturatingAddSeconds(now, MAX_DIRECT_MESSAGE_TTL_SECONDS));
            if (capacity_request.expires_at <= now) {
                throw ApplicationError(ErrorKind::WALLET,
                                   "PAYMASTER_CAPACITY_REQUEST_EXPIRED");
            }
            const std::vector<unsigned char> capacity_bytes =
                SerializeCapacityRequest(capacity_request);
            if (!store.PrepareCapacityRequest(request_id, attempt.attempt_id,
                                              capacity_bytes, now, error) ||
                !store.GetAttempt(attempt.attempt_id, attempt)) {
                throw ApplicationError(ErrorKind::WALLET,
                                   error.empty() ? "PAYMASTER_ATTEMPT_NOT_FOUND" : error);
            }
        } else {
            try {
                CDataStream stream{attempt.capacity_request, SER_NETWORK,
                                   ::PROTOCOL_VERSION};
                stream >> capacity_request;
                if (!stream.empty() ||
                    SerializeCapacityRequest(capacity_request) !=
                        attempt.capacity_request) {
                    throw std::ios_base::failure("non-canonical capacity request");
                }
            } catch (const std::ios_base::failure&) {
                throw ApplicationError(ErrorKind::WALLET,
                                   "PAYMASTER_PERSISTED_CAPACITY_REQUEST_CORRUPT");
            }
        }

    }

    if (capacity_request.expires_at <= now && attempt.capacity_snapshot.snapshot_id.IsNull()) {
        RecordUnavailableClientProvider(store, session, attempt, now);
        node->connman->ReleasePaymasterConnection(PaymentChannelKey(*wallet, session, provider_id, attempt.SigningOrder()));
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_CAPACITY_REQUEST_EXPIRED");
    }
    PaymasterCapacityProof capacity_proof;
    bool capacity_ready = !attempt.capacity_snapshot.snapshot_id.IsNull();
    if (!capacity_ready) {
        capacity_ready = TryCommitClientCapacityProof(
            *context.paymaster, store, input, session, attempt,
            capacity_request, *node->chainman, now, error);
    }
    if (!DrainClientAttemptEquivocations(
            *context.paymaster, store, session, attempt, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    if (!capacity_ready) {
        const auto transport = node->connman->RequestPaymasterConnection(
            PaymentChannelKey(*wallet, session, provider_id, attempt.SigningOrder()), candidate.endpoint, privacy == PrivacyProfile::HIGH);
        const NodeId peer_id = transport.lease && transport.state == DirectState::READY ? transport.lease->peer_id.load() : -1;
        bool capacity_queued{false};
        bool capacity_connection_pending{transport.Pending()};
        if (peer_id == -1) {
            if (!capacity_connection_pending) {
                if (transport.state == DirectState::CONNECT_FAILED || transport.state == DirectState::FAILED ||
                    transport.state == DirectState::EXPIRED) {
                    RecordUnavailableClientProvider(store, session, attempt, now);
                }
                throw ApplicationError(ErrorKind::NODE_CAPACITY, PaymasterTransportError(transport.state));
            }
        } else {
            const uint256 message_id = Hash(attempt.capacity_request);
            capacity_queued =
                context.paymaster->QueueCapacityRequest(
                    peer_id, message_id, attempt.capacity_request.size(),
                    capacity_request, now);
            if (!capacity_queued) {
                throw ApplicationError(ErrorKind::NODE_CAPACITY,
                                   "PAYMASTER_DIRECT_QUEUE_FULL");
            }
            node->connman->WakeMessageHandler();
        }
        if (!FindClientSession(request_id, store, session)) {
            throw ApplicationError(ErrorKind::WALLET,
                               "PAYMASTER_SESSION_NOT_FOUND");
        }
        PaymentResult result = CaptureClientPaymentOutcome(*wallet, request_id);
        result.transport = CapturePaymasterTransport(*node->connman, transport.state);
        result.queued = capacity_queued;
        result.connection_pending = capacity_connection_pending;
        result.capacity_pending = true;
        return result;
    }
    try {
        CDataStream stream{attempt.capacity_snapshot.capacity_proof,
                           SER_NETWORK, ::PROTOCOL_VERSION};
        stream >> capacity_proof;
        if (!stream.empty() ||
            SerializeCapacityProof(capacity_proof) !=
                attempt.capacity_snapshot.capacity_proof) {
            throw std::ios_base::failure("non-canonical capacity proof");
        }
    } catch (const std::ios_base::failure&) {
        throw ApplicationError(ErrorKind::WALLET,
                           "PAYMASTER_PERSISTED_CAPACITY_PROOF_CORRUPT");
    }
    // Re-run the same full firewall immediately before any intent
    // signature or network disclosure. A now-spent capacity outpoint
    // invalidates the attempt without exposing the user's intent.
    if (!ValidateCapacityProofAgainstChainstate(
            capacity_proof, capacity_request, attempt.provider_identity_key,
            *node->chainman, now, error)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, error);
    }
    return std::nullopt;
}

ClientQuoteRequest PrepareClientQuoteRequest(ClientQuoteOperation& operation)
{
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& request_id = operation.input.request_id;
    auto& restricted_descriptor = operation.restricted_descriptor;
    auto& restricted_capability = operation.restricted_capability;
    auto& session = operation.session;
    auto& attempt = operation.attempt;
    auto& intent = operation.intent;
    LOCK(wallet->cs_wallet);
    if (!FindClientSession(request_id, store, session) || !store.GetAttempt(attempt.attempt_id, attempt))
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_ATTEMPT_DATABASE_READ");
    PaymasterQuoteRequest quote_request;
    std::vector<unsigned char> request_bytes;
    if (attempt.quote_request.empty()) {
        if (wallet->IsLocked()) {
            if (session.state == SessionState::INPUTS_RESERVED &&
                !store.TransitionSession(request_id, SessionState::AWAITING_WALLET_UNLOCK,
                                         PendingPhase::NONE, {}, now, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
        } else {
            if ((session.state == SessionState::INPUTS_RESERVED ||
                 session.state == SessionState::AWAITING_WALLET_UNLOCK) &&
                !store.TransitionSession(request_id, SessionState::AWAITING_USER_SIGNATURE,
                                         PendingPhase::NONE, {}, now, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            if (!DrainClientAttemptEquivocations(
                    *context.paymaster, store, session, attempt,
                    error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            std::vector<XOnlyPubKey> output_keys;
            if (!SignPaymentIntentInputs(*wallet, intent, now, attempt.SigningOrder(), output_keys, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            std::vector<std::vector<unsigned char>> signatures;
            for (const auto& proof : intent.user_input_proofs)
                signatures.push_back(proof.signature);
            intent.user_input_proofs.clear();
            PaymasterQuoteRequest proposed;
            if (attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST || intent.IsCanonicalBatch()) proposed.version = ProviderFirstQuoteVersion(intent);
            proposed.intent = intent;
            proposed.restricted_descriptor = restricted_descriptor;
            proposed.restricted_capability = restricted_capability;
            proposed.invoice_commitment = operation.input.invoice_commitment;
            proposed.merchant_voucher = operation.input.merchant_voucher;
            auto finalized = FinalizeQuoteRequest(std::move(proposed), output_keys, signatures, now, attempt.SigningOrder(), error);
            if (!finalized) throw ApplicationError(ErrorKind::WALLET, error);
            quote_request = std::move(*finalized);
            request_bytes = SerializeQuoteRequest(quote_request);
            if (!store.FinalizePaymentIntent(request_id, attempt.attempt_id,
                                             SerializeRedactedQuoteRequest(quote_request),
                                             now, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            if (!store.GetAttempt(attempt.attempt_id, attempt)) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_ATTEMPT_NOT_FOUND");
            }
        }
    } else {
        try {
            CDataStream stream{attempt.quote_request, SER_NETWORK, ::PROTOCOL_VERSION};
            stream >> quote_request;
            if (!stream.empty()) throw std::ios_base::failure("trailing request data");
        } catch (const std::ios_base::failure&) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_PERSISTED_REQUEST_CORRUPT");
        }
        quote_request.restricted_descriptor = restricted_descriptor;
        quote_request.restricted_capability = restricted_capability;
        quote_request.merchant_voucher = operation.input.merchant_voucher;
        if (quote_request.intent.expires_at <= now) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               "PAYMASTER_QUOTE_REQUEST_EXPIRED");
        }
        if (!ValidateQuoteRequestEnvelope(quote_request, Params().GenesisBlock().GetHash(),
                                          now, attempt.SigningOrder(), error)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT, error);
        }
        request_bytes = SerializeQuoteRequest(quote_request);
    }
    return {std::move(quote_request), std::move(request_bytes)};
}

void ExchangeClientQuoteRequest(ClientQuoteOperation& operation, const ClientQuoteRequest& request)
{
    const auto& input = operation.input;
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& provider_id = operation.input.provider_id;
    const auto& request_id = operation.input.request_id;
    const auto& privacy = operation.input.privacy;
    auto& effective_fee_cap = operation.effective_fee_cap;
    auto& candidate = operation.candidate;
    auto& session = operation.session;
    auto& attempt = operation.attempt;
    auto& node = operation.node;
    auto& queued = operation.queued;
    auto& connection_pending = operation.connection_pending;
    const auto& quote_request = request.request;
    const auto& request_bytes = request.bytes;
    bool quote_received{false};
    if (!request_bytes.empty()) {
        // Pairwise equivocation is signature/binding evidence, not an
        // authorization decision. Record it before any rejected quote
        // is acknowledged by the deeper local spend firewall.
        if (!DrainClientAttemptEquivocations(
                *context.paymaster, store, session, attempt, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        auto response_lease = context.paymaster->LeaseQuoteResponses(
            request_id, session.session_id, provider_id,
            GetPaymentIntentHash(quote_request.intent),
            MAX_DIRECT_INBOX_MESSAGES_PER_SESSION);
        quote_received = TryCommitClientQuoteResponse(
            *context.paymaster, *wallet, *node, store, input, session, attempt,
            quote_request, candidate, effective_fee_cap, response_lease.Messages(), now, error);

        NodeId peer_id{-1};
        if (!quote_received && attempt.state == AttemptState::CANDIDATE) {
            const auto transport = node->connman->RequestPaymasterConnection(
                PaymentChannelKey(*wallet, session, provider_id, attempt.SigningOrder()), candidate.endpoint, privacy == PrivacyProfile::HIGH);
            peer_id = transport.lease && transport.state == DirectState::READY ? transport.lease->peer_id.load() : -1;
            if (peer_id == -1) {
                connection_pending = transport.Pending();
                if (!connection_pending) {
                    if (transport.state == DirectState::CONNECT_FAILED || transport.state == DirectState::FAILED ||
                        transport.state == DirectState::EXPIRED) {
                        RecordUnavailableClientProvider(store, session, attempt, now);
                    }
                    throw ApplicationError(ErrorKind::NODE_CAPACITY, PaymasterTransportError(transport.state));
                }
            } else {
                const uint256 message_id = Hash(request_bytes);
                queued = context.paymaster->QueueOutboundDirectMessage(
                             peer_id, message_id, request_bytes.size(), DirectPayload{quote_request}, now);
                if (!queued) throw ApplicationError(ErrorKind::NODE_CAPACITY,
                                                "PAYMASTER_DIRECT_QUEUE_FULL");
                node->connman->WakeMessageHandler();
            }
        }
    }
}

PaymentResult CaptureClientQuoteProgress(ClientQuoteOperation& operation)
{
    PaymentResult effects;
    effects.session_id = operation.session.session_id;
    effects.session_state = operation.session.state;
    effects.attempt_id = operation.attempt.attempt_id;
    effects.attempt_state = operation.attempt.state;
    if (!operation.attempt.template_commitment.IsNull()) {
        effects.template_commitment = operation.attempt.template_commitment;
    }
    effects.queued = operation.queued;
    effects.connection_pending = operation.connection_pending;
    effects.capacity_pending = false;
    return CaptureClientPaymentOutcome(operation.wallet, operation.input.request_id, effects);
}

void ValidateAutomaticPaymentPreparation(AutomaticPaymentOperation& operation)
{
    const auto& input = operation.input;
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    ValidateClientPaymentOptions(input);
    if (input.amount < 100 || input.amount > MAX_DD_OUTPUT_CENTS)
        throw ApplicationError(ErrorKind::INVALID_INPUT, "Paymaster amount or fee cap is out of range");
    if (input.prepare_only && input.authorization_commitment)
        throw ApplicationError(ErrorKind::INVALID_INPUT, "prepare_only and authorization_commitment are mutually exclusive");
    if (input.preferred_provider.has_value() != input.preferred_offer.has_value())
        throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_PREFERRED_OFFER_PAIR_REQUIRED");
    if (!input.batch_recipients.empty()) {
        std::string error;
        const auto total = ValidatePaymentBatch(input.batch_recipients, Params(), error);
        if (!total || total->value != input.amount ||
            (input.canonical_batch && !IsCanonicalPaymentBatch(input.batch_recipients))) {
            throw ApplicationError(ErrorKind::INVALID_INPUT, error.empty() ? "PAYMASTER_BATCH_OPTIONS" : error);
        }
    }
    LoadClientPaymentReplay(*wallet, operation.store, input, DDCents{input.amount}, operation.preset_inputs);
    std::string readiness_error;
    if (!CheckPaymasterClientReadiness(*wallet, context, readiness_error))
        throw ApplicationError(ErrorKind::GENERAL, readiness_error);
    if (!CheckPaymasterPrivacyReadiness(input.privacy, context, readiness_error))
        throw ApplicationError(ErrorKind::GENERAL, readiness_error);
    operation.now = GetTime();
}

} // namespace

PaymentResult ExchangeProviderFirstAuthorization(
    WalletContext& context, CWallet& wallet, const PaymentSession& session, const ProviderAttempt& attempt,
    const uint256& manifest_id, bool retry_transport)
{
    PaymasterStore store{wallet};
    PaymentIntent intent;
    PaymasterQuote quote;
    CollaborativePSBTTemplate trusted;
    ProviderFirstSignatureRequest approval;
    ProviderFirstSignatureResponse saved;
    std::string error;
    if (!CheckPaymentRelayProfile(attempt.privacy_profile, CollaborativeSigningOrder::PROVIDER_FIRST, error)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, error);
    }
    if (!CheckPaymasterPrivacyReadiness(attempt.privacy_profile, context, error)) {
        throw ApplicationError(ErrorKind::GENERAL, error);
    }
    const int64_t now{GetTime()};
    {
        LOCK(wallet.cs_wallet);
        WalletBatch batch{wallet.GetDatabase()};
        if (!LoadAttemptAuthorizationArtifacts(attempt, intent, quote, trusted, error) ||
            !ValidateClientAuthorizationOwnership(wallet, attempt.client_manifest, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        const auto status{batch.ReadPaymasterProviderFirstApproval(attempt.commit_key, approval)};
        if (status == DatabaseReadStatus::NOT_FOUND) {
            if (attempt.client_manifest.manifest_id != manifest_id) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH");
            }
            // Check before signing control proofs. The store checks the
            // current session again before persisting or relaying approval.
            bool restore_uncertain{false};
            if (!store.CheckClientRestoreUncertainty(session, restore_uncertain, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            if (restore_uncertain) {
                throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_CLIENT_RESTORE_AUTHORIZATION_UNCERTAIN");
            }
            if (wallet.IsLocked()) return CaptureClientPaymentOutcome(wallet, session.request_id);
            approval.version = ProviderFirstQuoteVersion(intent);
            approval.genesis_hash = intent.genesis_hash;
            approval.provider_id = attempt.provider_id;
            approval.request_id = session.request_id;
            approval.session_id = session.session_id;
            approval.quote_id = attempt.quote_id;
            approval.commit_key = attempt.commit_key;
            approval.quote_hash = GetPaymasterQuoteSignatureHash(quote);
            approval.client_manifest_id = manifest_id;
            for (size_t i{0}; i < trusted.input_roles.size(); ++i) {
                if (trusted.input_roles[i] != InputRole::USER_DD) continue;
                const auto& input = trusted.psbt.tx->vin[i].prevout;
                CTxOut prevout;
                Bip86ControlSignature control;
                if (!trusted.psbt.GetInputUTXO(prevout, i) ||
                    SignPaymasterBip86Control(wallet, input, prevout.scriptPubKey,
                        GetProviderFirstInputApprovalHash(approval, input), control) != Bip86ControlSigningError::NONE) {
                    throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_PROVIDER_FIRST_APPROVAL_SIGNING_FAILED");
                }
                approval.input_approvals.push_back({input, std::move(control.signature)});
            }
        } else if (status != DatabaseReadStatus::FOUND) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_PROVIDER_FIRST_APPROVAL_CONFLICT");
        }
        if (!store.AcceptClientAuthorization(session.request_id, attempt.attempt_id, manifest_id,
                                             GetTime(), &approval, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        const auto response_status{batch.ReadPaymasterProviderFirstResponse(attempt.commit_key, saved)};
        if (response_status == DatabaseReadStatus::FOUND) {
            if (!store.StoreClientProviderFirstResponse(attempt.attempt_id, saved, now, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            PaymentResult result = CaptureClientPaymentOutcome(wallet, session.request_id);
            result.processed = true;
            result.psbt = saved.provider_psbt;
            return result;
        }
        if (response_status != DatabaseReadStatus::NOT_FOUND) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_PROVIDER_FIRST_RESPONSE_CONFLICT");
        }
    }

    Manager& manager{*context.paymaster};
    const auto responses = manager.LeaseProviderFirstSignatureResponses(
        session.request_id, session.session_id, attempt.provider_id, MAX_DIRECT_INBOX_MESSAGES_PER_SESSION);
    auto* node = wallet.chain().context();
    if (!node || !node->connman) throw ApplicationError(ErrorKind::INTERNAL, "Node context unavailable");
    const DirectKey key{PaymentChannelKey(wallet, session, attempt.provider_id, attempt.SigningOrder())};
    for (const DirectMessage& message : responses.Messages()) {
        const auto* response{std::get_if<ProviderFirstSignatureResponse>(&message.payload)};
        if (!response || !ValidateProviderFirstSignatureResponse(
                *response, approval, intent, quote, attempt.provider_identity_key, trusted, now, error)) {
            if (!AcknowledgeRejectedDirectMessage(manager, message, error)) throw ApplicationError(ErrorKind::WALLET, error);
            continue;
        }
        PaymentResult result;
        {
            LOCK(wallet.cs_wallet);
            if (!store.StoreClientProviderFirstResponse(attempt.attempt_id, *response, now, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            result = CaptureClientPaymentOutcome(wallet, session.request_id);
            result.processed = true;
            result.psbt = response->provider_psbt;
        }
        if (!manager.AcknowledgeDirectMessagesIfPresent({message.message_id})) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_DIRECT_INBOX_ACK_CONFLICT");
        }
        node->connman->ReleasePaymasterConnection(key);
        return result;
    }

    if (retry_transport) node->connman->RetryPaymasterConnection(key);
    const auto connection{node->connman->RequestPaymasterConnection(
        key, LookupNumeric(attempt.provider_endpoint), attempt.privacy_profile == PrivacyProfile::HIGH)};
    PaymentResult result = CaptureClientPaymentOutcome(wallet, session.request_id);
    result.processed = false;
    result.queued = false;
    result.connection_pending = connection.Pending();
    result.transport = CapturePaymasterTransport(*node->connman, connection.state);
    if (connection.Pending()) return result;
    if (connection.state != DirectState::READY || !connection.lease || connection.lease->peer_id.load() < 0) {
        throw ApplicationError(ErrorKind::NODE_CAPACITY, PaymasterTransportError(connection.state));
    }
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << approval;
    if (!manager.QueueOutboundDirectMessage(connection.lease->peer_id.load(), Hash(MakeUCharSpan(stream)),
                                            stream.size(), DirectPayload{approval}, GetTime())) {
        throw ApplicationError(ErrorKind::NODE_CAPACITY, "PAYMASTER_DIRECT_QUEUE_FULL");
    }
    node->connman->WakeMessageHandler();
    result.queued = true;
    return result;
}

namespace {

std::optional<PaymentResult> TryResumeAutomaticPaymentAuthorization(AutomaticPaymentOperation& operation)
{
    const auto& input = operation.input;
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& request_id = operation.input.request_id;
    const auto& address = operation.input.address;
    const auto& fee_cap = operation.input.fee_cap;
    const auto& requested_mode = operation.input.mode;
    const auto& privacy = operation.input.privacy;
    const auto& selection = operation.input.selection;
    const auto& subtract_fee = operation.input.subtract_fee;
    const auto& send_all = operation.input.send_all;
    const auto& amount = operation.input.amount;
    const auto& supplied_authorization_commitment = operation.input.authorization_commitment;
    auto& preset_inputs = operation.preset_inputs;
    const auto replay = LoadClientPaymentReplay(*wallet, store, input, DDCents{amount}, preset_inputs);
    if (replay && !IsTerminal(replay->session.state)) {
        PaymentSession durable_session = replay->session;
        ProviderAttempt durable_attempt;
        PaymentIntent durable_intent;
        PaymasterQuote durable_quote;
        if (FindDurableClientAuthorizationAttempt(
                *wallet, store, durable_session, now, durable_attempt,
                durable_intent, durable_quote, error)) {
            ValidatePreferredClientOffer(input, store, durable_session);
            paymaster_app::ClientOrderRequest replayed;
            replayed.request_id = request_id;
            replayed.mode = requested_mode;
            replayed.privacy = privacy;
            replayed.selection = selection;
            if (input.batch_recipients.empty()) {
                replayed.recipient_script = GetScriptForDestination(CDigiDollarAddress{address}.GetDigiDollarDestination());
            }
            replayed.batch_recipients = input.batch_recipients;
            replayed.requested_amount = amount;
            replayed.subtract_fee = subtract_fee;
            replayed.send_all = send_all;
            replayed.fee_cap = fee_cap;
            if (preset_inputs) replayed.inputs = *preset_inputs;
            if (!paymaster_app::ClientOrderMatchesRequest(durable_session, durable_attempt,
                                                          durable_intent, durable_quote, replayed)) {
                throw ApplicationError(
                    ErrorKind::WALLET,
                    "PAYMASTER_PERSISTED_CLIENT_ORDER_CONFLICT");
            }
            if (!DrainClientSessionEquivocations(
                    *context.paymaster, store, durable_session, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            PaymentResult resume = CaptureClientPaymentOutcome(*wallet, request_id);
            if (!supplied_authorization_commitment) return resume;
            if (*supplied_authorization_commitment !=
                durable_attempt.client_manifest.manifest_id) {
                throw ApplicationError(
                    ErrorKind::WALLET,
                    "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH");
            }
            if (durable_attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST) {
                return ExchangeProviderFirstAuthorization(context, *wallet, durable_session, durable_attempt,
                    *supplied_authorization_commitment, input.retry_transport);
            }

            // A provider can commit and broadcast the exact transaction
            // between two client polls. Consume and validate that signed
            // result before attempting to queue the already-authorized USER
            // PSBT again. Otherwise the retry firewall correctly observes
            // the provider Capacity outpoint as spent, but reports a false
            // failure even though it was spent by the exact final transaction
            // that is waiting in the result inbox.
            PaymentResult provider_result = ProcessPaymasterResult(context, *wallet, request_id);
            if (provider_result.processed.value_or(false)) {
                return provider_result;
            }

            // The exact final transaction may already be in stem relay or
            // the mempool even when there is no unread result envelope left
            // (for example, immediately after the first successful automatic
            // poll or after a restart).  Its Capacity inputs are necessarily
            // spent by that transaction.  Return the durable status instead
            // of re-running walletprocesspaymasterpsbt, which would otherwise
            // misclassify the known exact spend as a foreign Capacity spend.
            if (durable_session.state == SessionState::STEMPOOL ||
                durable_session.state == SessionState::MEMPOOL ||
                !durable_session.final_txid.IsNull()) {
                PaymentResult committed = CaptureSessionPayment(durable_session, &store);
                return committed;
            }

            if (wallet->IsLocked() &&
                durable_attempt.state == AttemptState::QUOTED) {
                return resume;
            }

            if (input.retry_transport) {
                if (const auto* node = wallet->chain().context(); node && node->connman) {
                    node->connman->RetryPaymasterConnection(
                        PaymentChannelKey(*wallet, durable_session, durable_attempt.provider_id, durable_attempt.SigningOrder()));
                }
            }
            PaymentResult authorization = AuthorizePaymasterPSBT(context, *wallet,
                durable_attempt.unsigned_psbt, supplied_authorization_commitment);
            provider_result = ProcessPaymasterResult(context, *wallet, request_id);
            if (provider_result.processed.value_or(false)) {
                return provider_result;
            }
            return authorization;
        }
        if (!error.empty()) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        if (!DrainClientSessionEquivocations(
                *context.paymaster, store, durable_session, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
    }
    return std::nullopt;
}

// AUTO has no durable direct-payment manifest. Never let its preparation,
// commitment or UUID silently fall through to a non-idempotent ordinary send.
// Existing sessions always resume before checking the funding of a new order.
void CheckNewAutomaticPaymentFunding(AutomaticPaymentOperation& operation)
{
    PaymentSession existing;
    if (FindClientSession(operation.input.request_id, operation.store, existing)) return;
    auto* dd_wallet = operation.wallet.GetDDWallet();
    if (!dd_wallet) throw ApplicationError(ErrorKind::WALLET, "DigiDollar wallet not initialized");
    const auto& input = operation.input;
    const CAmount balance = dd_wallet->GetTotalDDBalance();
    if (input.amount > balance) {
        if (input.amount <= balance + dd_wallet->GetPendingDDBalance())
            throw ApplicationError(ErrorKind::INSUFFICIENT_FUNDS,
                "Insufficient confirmed DD balance; please wait for prior DigiDollar transfer confirmation and try again.");
        throw ApplicationError(ErrorKind::INSUFFICIENT_FUNDS,
            strprintf("Insufficient DD balance (have %d cents, need %d cents)", balance, input.amount));
    }
    if (input.mode != FeeMode::AUTO) return;
    std::vector<COutPoint> sweep_inputs;
    const auto* inputs = operation.preset_inputs;
    if (input.send_all) {
        CAmount total{0};
        std::string error;
        if (!dd_wallet->SelectAllSpendableDDCoins(input.amount, sweep_inputs, total, nullptr, error)) return;
        inputs = &sweep_inputs;
    }
    DDTransferPlan plan;
    std::string error;
    std::vector<std::pair<CDigiDollarAddress, CAmount>> recipients;
    if (input.batch_recipients.empty()) {
        recipients.emplace_back(CDigiDollarAddress{input.address}, input.amount);
    } else {
        for (const auto& entry : input.batch_recipients) {
            CTxDestination destination;
            if (!ExtractDestination(entry.script_pub_key, destination)) throw ApplicationError(ErrorKind::INVALID_INPUT, "PAYMASTER_BATCH_INVALID_RECIPIENT");
            recipients.emplace_back(CDigiDollarAddress{EncodeDigiDollarAddress(destination)}, entry.amount.value);
        }
    }
    if (dd_wallet->PlanFundedDigiDollarTransfer(recipients, plan, error, inputs)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT,
            "PAYMASTER_AUTO_DIRECT_REQUIRES_EXPLICIT_DGB",
            "PAYMASTER_AUTO_DIRECT_REQUIRES_EXPLICIT_DGB: suitable DGB fee inputs are available; select fee_mode dgb explicitly to sign and broadcast a direct payment.",
            ErrorDisposition::RETRY_BEFORE_EXECUTION);
    }
    if (plan.error_code == DDTransferPlanError::INSUFFICIENT_DGB_FEE_INPUTS) return;
    // A paid offer can absorb a direct transfer's sub-minimum change exactly.
    // Require a genuine DGB shortfall as well, and keep the original DD error
    // for other failures. Fee deduction and sweeps have a fixed total.
    if (!input.subtract_fee && input.fee_cap > 0) {
        const auto change = dd_wallet->UnfundedSmallDDChange(plan, inputs);
        if (change && *change <= input.fee_cap) {
            operation.required_change_fee = *change;
            return;
        }
    }
    throw ApplicationError(ErrorKind::WALLET, strprintf("Transfer preflight failed: %s", error));
}

void PrepareAutomaticPaymentSponsorship(AutomaticPaymentOperation& operation)
{
    const auto& input = operation.input;
    CWallet* const wallet = &operation.wallet;
    auto& error = operation.error;
    const auto& address = operation.input.address;
    const auto& fee_cap = operation.input.fee_cap;
    const auto& privacy = operation.input.privacy;
    const auto& amount = operation.input.amount;
    const bool restricted = operation.input.identity_key || operation.input.descriptor || operation.input.capability;
    auto& restricted_identity_key = operation.restricted_identity_key;
    auto& restricted_descriptor = operation.restricted_descriptor;
    auto& restricted_capability = operation.restricted_capability;
    auto& restricted_candidate = operation.restricted_candidate;
    auto& effective_fee_cap = operation.effective_fee_cap;
    // Do not apply the new-request gate to the durable authorization resume above.
    if (restricted && !CheckNewSponsorshipScope(SponsorshipScope::RESTRICTED, error)) {
        throw ApplicationError(ErrorKind::INVALID_INPUT, error);
    }
    effective_fee_cap =
        EffectiveClientServiceFeeCap(*wallet, DDCents{fee_cap}, error);
    if (effective_fee_cap.value < 0) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    if (restricted) {
        const std::vector<unsigned char> key_bytes =
            *input.identity_key;
        if (key_bytes.size() != 32) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               "provider_identity_key must be exactly 32 bytes");
        }
        restricted_identity_key.emplace(MakeUCharSpan(key_bytes));
        RestrictedServiceDescriptor descriptor;
        SponsorshipCapability capability;
        const CDigiDollarAddress dd_address{address};
        const CScript recipient_script = GetScriptForDestination(dd_address.GetDigiDollarDestination());
        if (!restricted_identity_key->IsFullyValid() ||
            !DeserializePaymasterBytes(*input.descriptor,
                                     "RESTRICTED_DESCRIPTOR", descriptor, error) ||
            !DeserializePaymasterBytes(*input.capability,
                                     "SPONSORSHIP_CAPABILITY", capability, error) ||
            !ValidateRestrictedServiceDescriptor(
                descriptor, *restricted_identity_key, Params().GenesisBlock().GetHash(),
                GetTime(), error, Params().GetChainType() == ChainType::REGTEST) ||
            !ValidateSponsorshipCapability(
                capability, descriptor, recipient_script, DDCents{amount},
                capability.payment_request_nonce, Params().GenesisBlock().GetHash(),
                GetTime(), error)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               error.empty() ? "PAYMASTER_INVALID_RESTRICTED_CONTEXT" : error);
        }
        node::NodeContext* node = wallet->chain().context();
        if (!node || !node->chainman ||
            !ValidateRestrictedAdmissionProofs(descriptor, *restricted_identity_key,
                                               *node->chainman, error)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               error.empty() ? "PAYMASTER_RESTRICTED_ADMISSION_UNAVAILABLE" : error);
        }
        if (!IsEndpointAllowedForPrivacyProfile(descriptor.p2p_endpoint, privacy,
                                               Params().GetChainType() == ChainType::REGTEST)) {
            throw ApplicationError(ErrorKind::INVALID_INPUT,
                               privacy == PrivacyProfile::HIGH ? "High privacy requires an onion restricted provider" :
                                                                 "PAYMASTER_ENDPOINT_INVALID");
        }
        restricted_candidate.provider_id = descriptor.provider_id;
        restricted_candidate.identity_key = *restricted_identity_key;
        restricted_candidate.display_name = descriptor.sponsor_display_name;
        restricted_candidate.endpoint = descriptor.p2p_endpoint;
        restricted_candidate.announcement_sequence = descriptor.admission_sequence;
        restricted_candidate.announcement_expires_at = descriptor.expires_at;
        restricted_candidate.terms = OfferTerms{descriptor.offer_id, descriptor.policy_hash,
                                                FundingModel::SPONSORED,
                                                SponsorshipScope::RESTRICTED, 0,
                                                DDCents{amount}, DDCents{amount}};
        restricted_candidate.payment = DDCents{amount};
        restricted_candidate.service_fee = DDCents{0};
        restricted_candidate.user_total = DDCents{amount};
        restricted_descriptor = std::move(descriptor);
        restricted_capability = std::move(capability);
    }
}

std::optional<PaymentResult> ResumeAutomaticPaymentSelection(AutomaticPaymentOperation& operation)
{
    const auto& input = operation.input;
    auto& context = operation.context;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& request_id = operation.input.request_id;
    const auto& amount = operation.input.amount;
    auto& persisted_selection = operation.persisted_selection;
    auto& persisted_inputs = operation.persisted_inputs;
    auto& attempted_providers = operation.attempted_providers;
    auto& active_attempt_id = operation.active_attempt_id;
    auto& persisted_session = operation.persisted_session;
    auto& have_persisted_session = operation.have_persisted_session;
    auto& preset_inputs = operation.preset_inputs;
    const auto replay = LoadClientPaymentReplay(operation.wallet, store, operation.input,
        DDCents{amount}, preset_inputs);
    have_persisted_session = replay.has_value();
    if (replay) persisted_session = replay->session;
    if (have_persisted_session) {
        ValidatePreferredClientOffer(input, store, persisted_session);
        if (IsTerminal(persisted_session.state)) {
            // The common replay guard already verified the original order,
            // including caller-supplied inputs after detail pruning.
            if (!DrainClientSessionEquivocations(
                    *context.paymaster, store, persisted_session, error)) {
                throw ApplicationError(ErrorKind::WALLET, error);
            }
            return CaptureSessionPayment(persisted_session, &store);
        }
        persisted_inputs = replay->original_inputs;
        if (!persisted_session.attempt_ids.empty()) {
            for (const uint256& attempt_id : persisted_session.attempt_ids) {
                ProviderAttempt persisted_attempt;
                if (!store.GetAttempt(attempt_id, persisted_attempt) ||
                    persisted_attempt.unsigned_intent.empty()) {
                    throw ApplicationError(ErrorKind::WALLET,
                                       "PAYMASTER_PERSISTED_INTENT_CORRUPT");
                }
                attempted_providers.insert(persisted_attempt.provider_id);
                if (attempt_id != persisted_session.attempt_ids.back() ||
                    persisted_attempt.state == AttemptState::REJECTED ||
                    persisted_attempt.state == AttemptState::QUOTE_EXPIRED) {
                    continue;
                }
                PaymentIntent persisted_intent;
                try {
                    SpanReader stream{::PROTOCOL_VERSION, persisted_attempt.unsigned_intent};
                    stream >> persisted_intent;
                    if (!stream.empty()) throw std::ios_base::failure("trailing intent data");
                    if (persisted_attempt.SigningOrder() != input.signing_order ||
                        !PaymentIntentMatchesSigningOrder(persisted_intent, input.signing_order) ||
                        persisted_intent.user_dd_inputs != persisted_session.user_inputs) {
                        throw std::ios_base::failure("input binding mismatch");
                    }
                } catch (const std::ios_base::failure&) {
                    throw ApplicationError(ErrorKind::WALLET,
                                       "PAYMASTER_PERSISTED_INTENT_CORRUPT");
                }
                if (persisted_intent.expires_at <= now) {
                    if (persisted_attempt.signed_quote.empty() &&
                        (!persisted_attempt.quote_request.empty() ||
                         (!persisted_attempt.capacity_request.empty() && persisted_attempt.capacity_snapshot.snapshot_id.IsNull()))) {
                        RecordUnavailableClientProvider(store, persisted_session, persisted_attempt, now);
                    }
                    std::string abandon_error;
                    if (!store.AbandonClientAttemptForFallback(
                            request_id, attempt_id, now, abandon_error)) {
                        throw ApplicationError(ErrorKind::WALLET, abandon_error);
                    }
                } else {
                    persisted_selection = std::pair{persisted_attempt.provider_id,
                                                    persisted_intent.offer_id};
                    active_attempt_id = attempt_id;
                }
            }
        }
    }
    return std::nullopt;
}

void SelectAutomaticPaymentOffer(AutomaticPaymentOperation& operation)
{
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    const int64_t now = operation.now;
    auto& error = operation.error;
    const auto& request_id = operation.input.request_id;
    const auto& privacy = operation.input.privacy;
    const auto& selection = operation.input.selection;
    const auto& maximum_attempts = operation.input.maximum_attempts;
    const auto& subtract_fee = operation.input.subtract_fee;
    const auto& amount = operation.input.amount;
    const auto& preferred_provider = operation.input.preferred_provider;
    const auto& preferred_offer = operation.input.preferred_offer;
    const bool restricted = operation.input.identity_key || operation.input.descriptor || operation.input.capability;
    auto& restricted_candidate = operation.restricted_candidate;
    auto& effective_fee_cap = operation.effective_fee_cap;
    auto& persisted_selection = operation.persisted_selection;
    auto& attempted_providers = operation.attempted_providers;
    auto& active_attempt_id = operation.active_attempt_id;
    auto& persisted_session = operation.persisted_session;
    auto& have_persisted_session = operation.have_persisted_session;
    auto& selected = operation.selected;
    if (have_persisted_session) {
        std::string order_error;
        const auto order = LoadClientPaymentOrder(store, persisted_session, order_error);
        // V1 did not retain whether a preference was supplied. Exact accepted
        // or signed work already resumed above; never infer permission to
        // contact another provider from missing historical selection metadata.
        if (!order || order->version < 2)
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_CLIENT_SELECTION_REVIEW_REQUIRED");
        // A CREATED order can already bind its inputs before the first
        // provider attempt. Keep the same change constraint on retry or
        // fallback, without rerunning direct funding against today's DGB.
        if (!persisted_selection && operation.input.mode == FeeMode::AUTO && !subtract_fee && operation.persisted_inputs) {
            auto* dd_wallet = wallet->GetDDWallet();
            if (!dd_wallet) throw ApplicationError(ErrorKind::WALLET, "DigiDollar wallet not initialized");
            operation.required_change_fee = dd_wallet->SmallDDChange(amount, *operation.persisted_inputs);
        }
    }
    std::vector<PaymasterReliabilityRecord> records;
    if (!store.ListProviderReliability(records)) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_REPUTATION_DATABASE_READ");
    }
    std::map<PaymasterId, PaymasterReliabilityRecord> reputation;
    for (auto& record : records)
        reputation.emplace(record.provider_id, std::move(record));
    std::vector<OfferCandidate> candidates;
    if (operation.input.merchant_voucher) {
        CScript script;
        if (operation.input.batch_recipients.empty()) {
            script = GetScriptForDestination(CDigiDollarAddress{operation.input.address}.GetDigiDollarDestination());
        }
        candidates.push_back(SelectMerchantInvoiceOffer(*context.paymaster, operation.input, script,
                                                        DDCents{amount}, effective_fee_cap, now));
    } else if (restricted) {
        if (!EnsureProviderNotEquivocationBlocked(
                store, restricted_candidate.provider_id, error)) {
            throw ApplicationError(ErrorKind::WALLET, error);
        }
        candidates.push_back(restricted_candidate);
    } else {
        candidates = subtract_fee
            ? BuildGrossOfferCandidates(
                  context.paymaster->GetDirectory().List(now),
                  DDCents{amount}, FUNDING_MODEL_ALL, effective_fee_cap,
                  reputation, now, error, Params().GetChainType() == ChainType::REGTEST)
            : BuildOfferCandidates(
                  context.paymaster->GetDirectory().List(now),
                  DDCents{amount}, FUNDING_MODEL_ALL, effective_fee_cap,
                  reputation, now, error, Params().GetChainType() == ChainType::REGTEST);
        if (!error.empty()) throw ApplicationError(ErrorKind::INVALID_INPUT, error);
    }
    std::string fee_error;
    if (!FilterClientFeeEligibleOffers(*wallet, now, candidates, fee_error, error)) {
        throw ApplicationError(ErrorKind::WALLET, error);
    }
    if (candidates.empty() && !fee_error.empty()) throw ApplicationError(ErrorKind::WALLET, fee_error);
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                    [&](const OfferCandidate& candidate) {
                                        return (operation.required_change_fee && candidate.service_fee.value != *operation.required_change_fee) ||
                                               (operation.input.canonical_batch && !context.paymaster->GetDirectory().SupportsCanonicalBatch(candidate.provider_id, now)) ||
                                               (operation.input.signing_order == CollaborativeSigningOrder::PROVIDER_FIRST &&
                                                !context.paymaster->GetDirectory().SupportsProviderFirst(candidate.provider_id, now)) ||
                                               !IsEndpointAllowedForPrivacyProfile(candidate.endpoint, privacy,
                                            Params().GetChainType() == ChainType::REGTEST);
                                    }),
                     candidates.end());
    if (preferred_provider) {
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
            [&](const OfferCandidate& candidate) {
                return candidate.provider_id != *preferred_provider || candidate.terms.offer_id != *preferred_offer;
            }), candidates.end());
        if (candidates.empty()) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SELECTED_OFFER_UNAVAILABLE",
                have_persisted_session ? ErrorDisposition::RECONCILE : ErrorDisposition::RETRY_BEFORE_EXECUTION,
                !have_persisted_session && paymaster_app::ClientSessionAbsenceProvable(store));
        }
    }
    if (persisted_selection) {
        const auto candidate = std::find_if(candidates.begin(), candidates.end(),
                                            [&](const OfferCandidate& entry) {
                                                return entry.provider_id == persisted_selection->first &&
                                                       entry.terms.offer_id == persisted_selection->second;
                                            });
        if (candidate != candidates.end())
            selected = *candidate;
        else if (active_attempt_id) {
            // The saved attempt is still live; its offer is only missing from
            // the current directory or filters (cooldown, rolling budget,
            // restart). Resuming must neither discard that attempt nor
            // contact another provider: fallback and abandon_unsigned remain
            // explicit actions, and the state stays unchanged for a retry.
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SELECTED_OFFER_UNAVAILABLE",
                ErrorDisposition::RECONCILE, /*verified_session_absent=*/false);
        }
    }
    if (!persisted_selection) {
        if (persisted_session.attempt_ids.size() >= static_cast<size_t>(maximum_attempts)) {
            if (!persisted_session.attempt_ids.empty()) {
                std::string abandon_error;
                if (!store.AbandonUnsignedClientSession(
                        request_id, now, abandon_error)) {
                    throw ApplicationError(ErrorKind::WALLET, abandon_error);
                }
            }
            throw ApplicationError(ErrorKind::WALLET,
                               "PAYMASTER_MAXIMUM_PROVIDER_ATTEMPTS_REACHED");
        }
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                        [&](const OfferCandidate& candidate) {
                                            return attempted_providers.count(candidate.provider_id) != 0;
                                        }),
                         candidates.end());
        FastRandomContext rng;
        selected = SelectOfferCandidate(candidates, selection,
                                        effective_fee_cap, rng, error,
                                        subtract_fee);
    }
    if (!selected) {
        const std::string selection_error =
            subtract_fee && error == "PAYMASTER_NO_ELIGIBLE_OFFER"
                ? "PAYMASTER_NO_EXACT_GROSS_OFFER"
                : error;
        // A resumed order keeps its inputs and attempts unchanged: another
        // offer may appear within its own attempt limit and order window,
        // which the expiry job bounds. Fallback and abandon_unsigned remain
        // explicit actions.
        throw ApplicationError(ErrorKind::WALLET, selection_error,
            have_persisted_session ? ErrorDisposition::RECONCILE : ErrorDisposition::RETRY_BEFORE_EXECUTION,
                !have_persisted_session && paymaster_app::ClientSessionAbsenceProvable(store));
    }
}


PaymentResult AuthorizeAutomaticPaymentQuote(AutomaticPaymentOperation& operation, PaymentResult quote_result)
{
    auto& context = operation.context;
    CWallet* const wallet = &operation.wallet;
    auto& store = operation.store;
    auto& error = operation.error;
    const auto& request_id = operation.input.request_id;
    const auto& supplied_authorization_commitment = operation.input.authorization_commitment;
    const auto& psbt = quote_result.psbt;
    if (!psbt) {
        if (supplied_authorization_commitment) {
            throw ApplicationError(ErrorKind::WALLET,
                               "PAYMASTER_AUTHORIZATION_NOT_READY");
        }
        return quote_result;
    }

    if (!quote_result.unsigned_txid) {
        throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_AUTHORIZATION_TEMPLATE_MISSING");
    }
    ProviderAttempt authorization_attempt;
    const uint256& unsigned_txid = *quote_result.unsigned_txid;
    if (!store.GetAttemptByUnsignedTxid(unsigned_txid, authorization_attempt)) {
        throw ApplicationError(ErrorKind::WALLET,
                           "PAYMASTER_AUTHORIZATION_ATTEMPT_MISSING");
    }
    uint256 commitment;
    if (!GetValidatedClientAuthorizationCommitment(
            authorization_attempt, GetTime(), commitment, error)) {
        throw ApplicationError(
            ErrorKind::WALLET,
            error.empty() ? "PAYMASTER_CLIENT_AUTHORIZATION_INVALID" : error);
    }
    if (supplied_authorization_commitment &&
        *supplied_authorization_commitment != commitment) {
        throw ApplicationError(ErrorKind::WALLET,
                           "PAYMASTER_AUTHORIZATION_COMMITMENT_MISMATCH");
    }
    // A high-level call can never silently turn a freshly received quote into
    // a USER signature. The caller must round-trip the exact manifest hash.
    if (!supplied_authorization_commitment) return quote_result;

    if (authorization_attempt.SigningOrder() == CollaborativeSigningOrder::PROVIDER_FIRST) {
        PaymentSession session;
        if (!store.GetSessionByRequestId(request_id, session)) {
            throw ApplicationError(ErrorKind::WALLET, "PAYMASTER_SESSION_NOT_FOUND");
        }
        return ExchangeProviderFirstAuthorization(context, *wallet, session, authorization_attempt,
            *supplied_authorization_commitment, operation.input.retry_transport);
    }

    PaymentResult authorization;
    try {
        authorization = AuthorizePaymasterPSBT(context, *wallet, *psbt, supplied_authorization_commitment);
    } catch (const ApplicationError& failure) {
        if (failure.kind != ErrorKind::UNLOCK) throw;
        return CaptureClientPaymentOutcome(*wallet, request_id);
    }

    PaymentResult provider_result = ProcessPaymasterResult(context, *wallet, request_id);
    if (provider_result.processed.value_or(false)) {
        return provider_result;
    }
    return authorization;
}

} // namespace

static PaymentResult RequestPaymasterQuoteImpl(WalletContext& context, CWallet& wallet,
    const QuoteParameters& input, bool automatic_selection)
{
    ClientQuoteOperation operation{context, wallet, input};
    operation.automatic_selection = automatic_selection;
    ValidateClientQuotePreparation(operation);
    if (auto resumed = TryResumeClientQuoteAuthorization(operation)) return std::move(*resumed);
    PrepareClientQuoteSponsorship(operation);
    if (auto completed = SelectClientQuoteOffer(operation)) return std::move(*completed);
    if (auto completed = JoinClientQuoteSession(operation)) return std::move(*completed);
    if (auto waiting = PrepareClientQuoteAttempt(operation)) return std::move(*waiting);
    if (auto waiting = AdvanceClientQuoteCapacity(operation)) return std::move(*waiting);
    const auto request = PrepareClientQuoteRequest(operation);
    ExchangeClientQuoteRequest(operation, request);
    return CaptureClientQuoteProgress(operation);
}

PaymentResult RequestPaymasterQuote(WalletContext& context, CWallet& wallet, const QuoteParameters& input)
{
    return CaptureClientPaymentOutcome(wallet, input.request_id,
        RequestPaymasterQuoteImpl(context, wallet, input, false), ClientPaymentArtifact::UNSIGNED_TEMPLATE);
}

static PaymentResult RequestAutomaticPaymasterPaymentImpl(WalletContext& context, CWallet& wallet,
    const AutomaticPaymentParameters& input, const std::vector<COutPoint>* preset_inputs)
{
    AutomaticPaymentOperation operation{context, wallet, input, preset_inputs};
    ValidateAutomaticPaymentPreparation(operation);
    if (auto resumed = TryResumeAutomaticPaymentAuthorization(operation)) return std::move(*resumed);
    CheckNewAutomaticPaymentFunding(operation);
    PrepareAutomaticPaymentSponsorship(operation);
    if (auto completed = ResumeAutomaticPaymentSelection(operation)) return std::move(*completed);
    SelectAutomaticPaymentOffer(operation);
    auto* dd_wallet = wallet.GetDDWallet();
    if (!dd_wallet) throw ApplicationError(ErrorKind::WALLET, "DigiDollar wallet not initialized");
    AutomaticPaymentParameters bound_order = input;
    if (input.merchant_voucher) {
        bound_order.preferred_provider = operation.selected->provider_id;
        bound_order.preferred_offer = operation.selected->terms.offer_id;
    }
    auto joined = SelectOrJoinClientPaymentOrder(wallet, *dd_wallet, bound_order,
        operation.selected->user_total, operation.now, preset_inputs);
    if (IsTerminal(joined.session.state)) return CaptureSessionPayment(joined.session, &operation.store);
    auto inputs = std::move(joined.original_inputs);
    QuoteParameters quote;
    static_cast<ClientPaymentOptions&>(quote) = input;
    quote.provider_id = operation.selected->provider_id;
    quote.offer_id = operation.selected->terms.offer_id;
    quote.payment = operation.selected->payment.value;
    quote.requested_amount = input.amount;
    quote.inputs = std::move(inputs);
    return AuthorizeAutomaticPaymentQuote(operation, RequestPaymasterQuoteImpl(context, wallet, quote, true));
}

PaymentResult RequestAutomaticPaymasterPayment(WalletContext& context, CWallet& wallet,
    const AutomaticPaymentParameters& input, const std::vector<COutPoint>* preset_inputs)
{
    return CaptureClientPaymentOutcome(wallet, input.request_id,
        RequestAutomaticPaymasterPaymentImpl(context, wallet, input, preset_inputs));
}

} // namespace wallet::paymaster_app
