// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef DIGIBYTE_WALLET_PAYMASTERAPPLICATION_INTERNAL_H
#define DIGIBYTE_WALLET_PAYMASTERAPPLICATION_INTERNAL_H
#include <wallet/paymasterapplication.h>
#include <wallet/paymasterprovider.h>
#include <wallet/paymasterresults.h>
#include <wallet/paymasterstore.h>
#include <wallet/paymasterpsbt.h>
#include <wallet/walletdb.h>
#include <paymaster/validation.h>
#include <paymaster/client.h>
#include <interfaces/chain.h>
#include <streams.h>
#include <version.h>
#include <logging.h>
#include <functional>
#include <optional>
#include <string_view>
class CConnman;
class DigiDollarWallet;
namespace wallet::paymaster_app {
struct ClientPaymentOptions;
struct AutomaticPaymentParameters;
/** Resolve only the captured locator tip while it remains on the active chain.
 * Callers compare a fresh tip hash after inspecting wallet/index snapshots. */
std::optional<interfaces::BlockKey> ResolvePaymasterActiveTip(
    interfaces::Chain& chain, const CBlockLocator& locator);
SessionSnapshot CaptureSessionSnapshot(const DigiDollar::Paymaster::PaymentSession& session, const PaymasterStore* store = nullptr);
/** Optional replay metadata failure must not suppress payment observations or
 * access to already signed retry/recovery artifacts. */
std::optional<DigiDollar::Paymaster::ClientPaymentOrder> LoadClientPaymentOrder(
    const PaymasterStore& store, const DigiDollar::Paymaster::PaymentSession& session,
    std::string& error);
struct ClientPaymentReplay {
    DigiDollar::Paymaster::PaymentSession session;
    std::vector<COutPoint> original_inputs;
};
/** Atomically select or revalidate the original inputs and create/join their
 * immutable order. Network work and index waits belong outside this operation. */
ClientPaymentReplay SelectOrJoinClientPaymentOrder(CWallet& wallet, DigiDollarWallet& dd_wallet,
    const AutomaticPaymentParameters& input, DigiDollar::Paymaster::DDCents target,
    int64_t now, const std::vector<COutPoint>* preset_inputs = nullptr);
/** Read and bind an existing order before any preparation mutation. Explicit
 * original inputs also support exact legacy replay without optional metadata. */
std::optional<ClientPaymentReplay> LoadClientPaymentReplay(
    CWallet& wallet, PaymasterStore& store, const ClientPaymentOptions& input,
    DigiDollar::Paymaster::DDCents amount,
    const std::vector<COutPoint>* requested_inputs);
/** Revalidate an unreserved CREATED order through ordinary wallet selection,
 * retaining its original ordered inputs for normal payments and sweeps. */
bool SelectCreatedClientPaymentInputs(
    CWallet& wallet, DigiDollarWallet& dd_wallet,
    const DigiDollar::Paymaster::PaymentSession& session,
    const std::vector<COutPoint>& original_inputs,
    DigiDollar::Paymaster::DDCents target, std::vector<COutPoint>& inputs,
    CAmount& total, std::vector<CAmount>* amounts, std::string& error);
PaymentResult CaptureSessionPayment(const DigiDollar::Paymaster::PaymentSession& session, const PaymasterStore* store = nullptr);
enum class ClientPaymentArtifact { CURRENT, UNSIGNED_TEMPLATE };
/** One current wallet observation; transient effects survive only an exact
 * session/attempt/template/state match. No transport work runs under its lock. */
PaymentResult CaptureClientPaymentOutcome(CWallet& wallet, const std::string& request_id,
    const PaymentResult& operation = {}, ClientPaymentArtifact artifact = ClientPaymentArtifact::CURRENT);
/** Validate persisted client display terms without renewing expired authority. */
bool LoadClientIntentDisplayBinding(
    const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    std::string& recipient_address, std::string& error,
    DigiDollar::Paymaster::PaymentIntent* display_intent = nullptr);

template <typename T>
bool DeserializePaymasterBytes(const std::vector<unsigned char>& bytes, const char* field, T& decoded, std::string& error)
{
    try {
        CDataStream stream{bytes, SER_NETWORK, ::PROTOCOL_VERSION};
        stream >> decoded;
        if (!stream.empty()) throw std::ios_base::failure("trailing paymaster data");
    } catch (const std::ios_base::failure&) {
        error = strprintf("PAYMASTER_INVALID_%s_ENCODING", field);
        return false;
    }
    error.clear();
    return true;
}

using DigiDollar::Paymaster::CanonicalClientRequestHash;
/** Reconstruct retry identity without renewing historical sponsorship authority. */
uint256 CanonicalClientRequestHash(
    const ClientPaymentOptions& input, DigiDollar::Paymaster::DDCents order_amount,
    const std::vector<COutPoint>& inputs);
void RecordUnavailableClientProvider(PaymasterStore& store, const DigiDollar::Paymaster::PaymentSession& session,
                                     const DigiDollar::Paymaster::ProviderAttempt& attempt, int64_t now);
using FinalTransactionPresence = ExactFinalTransactionPresence;
TransportSnapshot CapturePaymasterTransport(const CConnman& connman,
    std::optional<DigiDollar::Paymaster::DirectState> state = std::nullopt);
class ProviderInboundMessageGuard final
{
public:
    ProviderInboundMessageGuard(
        DigiDollar::Paymaster::Manager& manager,
        const DigiDollar::Paymaster::DirectMessage& message) noexcept
        : m_manager{manager},
          m_message_id{message.message_id},
          m_uncaught_exceptions{std::uncaught_exceptions()}
    {
    }

    ProviderInboundMessageGuard(const ProviderInboundMessageGuard&) = delete;
    ProviderInboundMessageGuard& operator=(
        const ProviderInboundMessageGuard&) = delete;

    // A temporary admission limit leaves this exact request in the fair inbox.
    // No response, reservation release, or extension of its expiry is implied.
    void Defer() noexcept { m_deferred = true; }

    ~ProviderInboundMessageGuard()
    {
        if (m_deferred || std::uncaught_exceptions() != m_uncaught_exceptions) return;
        if (!m_manager.AcknowledgeDirectMessagesIfPresent({m_message_id})) {
            LogPrintf("Paymaster provider inbox acknowledgement failed\n");
        }
    }

private:
    DigiDollar::Paymaster::Manager& m_manager;
    const uint256 m_message_id;
    const int m_uncaught_exceptions;
    bool m_deferred{false};
};

struct RecoveryQueueState {
    bool queued{false};
    bool connection_pending{false};
    bool route_available{false};
};

struct PaymasterSubmitQueueState {
    bool queued{false};
    bool connection_pending{false};
    bool route_available{false};
};

struct ProviderCommitRecoveryResult {
    bool broadcast{false};
    bool already_confirmed{false};
    DigiDollar::Paymaster::PaymasterResult provider_result;
    std::string error;
};

DigiDollar::Paymaster::DirectKey PaymentChannelKey(
    const CWallet& wallet, const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::PaymasterId& provider);
DigiDollar::Paymaster::DirectKey PaymentChannelKey(
    const CWallet& wallet, const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::PaymasterId& provider,
    DigiDollar::Paymaster::CollaborativeSigningOrder order);
DigiDollar::Paymaster::DirectKey RecoveryChannelKey(
    const CWallet& wallet, const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery);
/** Transport only: call after canonical client closure; no financial release. */
void ReleaseClosedClientConnections(CWallet& wallet,
    const DigiDollar::Paymaster::PaymentSession& session);
void ReleaseClosedClientConnections(CWallet& wallet, const uint256& closed_session_id);
bool CompleteClientConfirmedFinal(CWallet& wallet, PaymasterStore& store,
    const std::string& request_id, int64_t now, bool& completed, std::string& error);
const char* PaymasterTransportError(DigiDollar::Paymaster::DirectState state);
std::optional<std::string> DigiDollarAddressForScript(const CScript& script);
std::vector<unsigned char> SerializeQuoteRequest(
    const DigiDollar::Paymaster::PaymasterQuoteRequest& quote_request);
std::vector<unsigned char> SerializeCapacityRequest(
    const DigiDollar::Paymaster::PaymasterCapacityRequest& request);
std::vector<unsigned char> SerializeCapacityProof(
    const DigiDollar::Paymaster::PaymasterCapacityProof& proof);
struct ValidatedClientCapacity {
    DigiDollar::Paymaster::PaymasterCapacityProof proof;
    DigiDollar::Paymaster::ValidatedCapacitySnapshot snapshot;
};
/** Live and staged proofs require the same current chain and request checks.
 * The wallet store still binds the snapshot to its payment or recovery. */
std::optional<ValidatedClientCapacity> ValidateClientCapacityCandidate(
    const std::vector<unsigned char>& encoded,
    const DigiDollar::Paymaster::PaymasterCapacityRequest& request,
    const XOnlyPubKey& identity, const ChainstateManager& chainman,
    int64_t now, std::string& error);
std::vector<DigiDollar::Paymaster::DirectMessage> SelectCapacityProofMessages(
    const std::vector<DigiDollar::Paymaster::DirectMessage>& messages,
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    const std::string& request_id,
    const uint256& session_id,
    const uint256& client_nonce);

std::vector<unsigned char> SerializeRedactedQuoteRequest(
    DigiDollar::Paymaster::PaymasterQuoteRequest quote_request);
std::vector<unsigned char> SerializeQuoteResponse(
    const DigiDollar::Paymaster::PaymasterQuoteResponse& quote_response);
bool AcknowledgeEquivocationMessages(
    DigiDollar::Paymaster::Manager& manager,
    const std::vector<DigiDollar::Paymaster::DirectMessage>& messages,
    std::string& error);
bool AcknowledgeRejectedDirectMessage(
    DigiDollar::Paymaster::Manager& manager,
    const DigiDollar::Paymaster::DirectMessage& message,
    std::string& error);

enum class ClientResultRetention { UNAUTHENTICATED, RETAINED, FAILED };
/** Protect an authenticated reply using only the accepted local manifest and
 * its identity bindings. Unavailable local evidence or an unauthenticated peer
 * reply is left for the caller's full validation; neither is acknowledged here.
 * Retention grants no signing, payment, persistence or broadcast authority. */
ClientResultRetention RetainAuthenticatedClientResult(
    DigiDollar::Paymaster::Manager& manager,
    const DigiDollar::Paymaster::DirectMessage& message,
    const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    int64_t now, std::string& error);
ClientResultRetention RetainAuthenticatedClientResult(
    DigiDollar::Paymaster::Manager& manager,
    const DigiDollar::Paymaster::DirectMessage& message,
    const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
    int64_t now, std::string& error);

// Drain conflicting signed messages into durable evidence before acknowledging
// their inbox leases, so a crash cannot erase an observed equivocation.
bool IsPermanentCapacityContinuationError(const std::string& error);
bool PersistPendingCapacityEquivocationPair(
    PaymasterStore& store,
    const uint256& attempt_id,
    const std::vector<DigiDollar::Paymaster::DirectMessage>& proofs,
    bool& found,
    std::string& error);
bool PersistPendingQuoteEquivocationPair(
    PaymasterStore& store,
    const uint256& attempt_id,
    const std::vector<DigiDollar::Paymaster::DirectMessage>& quotes,
    bool& found,
    std::string& error);
bool PersistPendingAlternativeRecoveryCapacityEquivocationPair(
    PaymasterStore& store,
    const uint256& recovery_id,
    const std::vector<DigiDollar::Paymaster::DirectMessage>& proofs,
    bool& found,
    std::string& error);
bool DrainClientAttemptEquivocations(
    DigiDollar::Paymaster::Manager& manager,
    PaymasterStore& store,
    const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    std::string& error,
    EquivocationBlockPolicy block_policy = EquivocationBlockPolicy::ENFORCE,
    bool lease_messages = true);
bool DrainClientSessionEquivocations(
    DigiDollar::Paymaster::Manager& manager,
    PaymasterStore& store,
    const DigiDollar::Paymaster::PaymentSession& session,
    std::string& error,
    EquivocationBlockPolicy active_block_policy =
        EquivocationBlockPolicy::OBSERVE_ONLY);
bool DrainAlternativeRecoveryCapacityEquivocations(
    DigiDollar::Paymaster::Manager& manager,
    PaymasterStore& store,
    const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
    std::string& error,
    EquivocationBlockPolicy block_policy = EquivocationBlockPolicy::ENFORCE,
    bool lease_messages = true);
bool DrainPendingAlternativeRecoveryCapacityEquivocations(
    DigiDollar::Paymaster::Manager& manager,
    PaymasterStore& store,
    const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
    const std::vector<unsigned char>& first_capacity_proof,
    std::string& error);

// Alternative-recovery messages are persisted and retried byte-for-byte;
// decoding therefore rejects both trailing bytes and non-canonical encodings.
template <typename T>
std::vector<unsigned char> SerializeRecoveryMessage(const T& message)
{
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << message;
    const auto bytes = MakeUCharSpan(stream);
    return {bytes.begin(), bytes.end()};
}

template <typename T>
bool DeserializeCanonicalRecoveryMessage(
    const std::vector<unsigned char>& encoded,
    T& message,
    std::string& error)
{
    try {
        SpanReader stream{::PROTOCOL_VERSION, encoded};
        stream >> message;
        if (!stream.empty() || SerializeRecoveryMessage(message) != encoded) {
            throw std::ios_base::failure("non-canonical recovery message");
        }
    } catch (const std::ios_base::failure&) {
        error = "PAYMASTER_PERSISTED_RECOVERY_CORRUPT";
        return false;
    }
    error.clear();
    return true;
}

template <typename T>
bool QueueRecoveryMessage(
    WalletContext& context,
    CWallet& wallet,
    const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
    const T& message,
    int64_t now,
    RecoveryQueueState& state,
    std::string& error);

bool BuildRecoveryParametersFromRecord(
    CWallet& wallet,
    const DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery,
    DigiDollar::Paymaster::AlternativeRecoveryParameters& parameters,
    std::string& error);
bool LoadAttemptAuthorizationArtifacts(
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    DigiDollar::Paymaster::PaymentIntent& intent,
    DigiDollar::Paymaster::PaymasterQuote& quote,
    DigiDollar::Paymaster::CollaborativePSBTTemplate& trusted,
    std::string& error);
bool HasDurableClientAuthorization(
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    int64_t observation_time);
enum class ClientReceiptDisposition { NO_MESSAGE, ACCEPTED, LOCALLY_COMPLETED };
/** Receipt never signs, submits or broadcasts. A final txid denotes durable
 * authenticated evidence, not a network observation or payment success. */
struct ClientResultReceipt {
    ClientReceiptDisposition disposition{ClientReceiptDisposition::NO_MESSAGE};
    std::optional<uint256> final_txid;
    PaymentResult payment;
};
ClientResultReceipt ReceivePaymasterResult(WalletContext& context, CWallet& wallet,
    const std::string& request_id);
ClientResultReceipt ReceiveAlternativePaymasterResult(WalletContext& context, CWallet& wallet,
    PaymasterStore& store, const DigiDollar::Paymaster::PaymentSession& session,
    DigiDollar::Paymaster::AlternativeRecoveryRecord& recovery, int64_t now);
/** Retain both result families before deeper local validation can fail, then
 * accept already received evidence. Disabled transport preserves local reads. */
void ReceiveAvailableClientResults(WalletContext& context, CWallet& wallet,
    const DigiDollar::Paymaster::PaymentSession& session, int64_t now);
/** Observe an already authorized exact payment; never sign, submit, or broadcast.
 * Returns true on completion and copies the full records before pruning can run.
 * Throws an ApplicationError on failed validation or persistence. */
bool ReconcileConfirmedClientPayment(
    CWallet& wallet, DigiDollar::Paymaster::PaymentSession& session,
    DigiDollar::Paymaster::ProviderAttempt& attempt);
bool QueuePersistedPaymasterSubmit(
    WalletContext& context,
    CWallet& wallet,
    const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    int64_t now,
    PaymasterSubmitQueueState& state,
    std::string& error);

// Durable authorization reconstruction and the final pre-broadcast firewall.
// These helpers must reload persisted artifacts instead of trusting earlier
// RPC-local objects across a database commit or wallet-signing boundary.
std::vector<unsigned char> SerializePaymentIntent(
    const DigiDollar::Paymaster::PaymentIntent& intent);
bool LoadTrustedTemplate(
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    DigiDollar::Paymaster::CollaborativePSBTTemplate& trusted,
    std::string& error);
bool ValidateDurableProviderUserAuthorization(
    PaymasterStore& store,
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    std::string& error);
bool FindDurableClientAuthorizationAttempt(
    CWallet& wallet,
    PaymasterStore& store,
    const DigiDollar::Paymaster::PaymentSession& session,
    int64_t observation_time,
    DigiDollar::Paymaster::ProviderAttempt& attempt,
    DigiDollar::Paymaster::PaymentIntent& intent,
    DigiDollar::Paymaster::PaymasterQuote& quote,
    std::string& error);
bool GetValidatedClientAuthorizationCommitment(
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    int64_t now,
    uint256& commitment,
    std::string& error);
std::vector<unsigned char> SerializePSBT(
    const PartiallySignedTransaction& psbt);
std::vector<unsigned char> SerializeTransaction(
    const CMutableTransaction& transaction);
/** Look up local evidence only. Callers must validate the complete transaction
 * against their accepted template before using it to resume an authorization. */
CTransactionRef FindLocalPaymasterFinal(CWallet& wallet, const uint256& txid);
bool PreflightFinalPaymasterTransaction(
    CWallet& wallet,
    const CTransactionRef& transaction,
    FinalTransactionPresence& presence,
    std::string& error,
    ExactFinalTxIndexMode txindex_mode = ExactFinalTxIndexMode::WAIT_FOR_SYNC,
    std::optional<DigiDollar::Paymaster::ExactFinalTransactionProof>* final_proof = nullptr,
    PaymasterFinalizationFailure* failure = nullptr);
bool MarkFinalValidationFailureRecoverable(
    PaymasterStore& store,
    const DigiDollar::Paymaster::PaymentSession& session,
    const DigiDollar::Paymaster::ProviderAttempt& attempt,
    int64_t now,
    std::string& error);
/** One receive core for both client result families, payment results and
 * alternative recovery results. It decides what happens to the first leased
 * direct message of a family; a message it leaves alone stays queued.
 * - Reject() runs the family's durable marker, if any, acknowledges the
 *   refused message and reports the refusal as invalid input.
 * - PreflightFinal() checks a received final against local node state. A
 *   local failure keeps the message queued for a retry. A definitive refusal
 *   runs the marker and consumes the message, so a final that can never pass
 *   no longer fails every later refresh, retry and resume. Exact provider
 *   replay can still return the same final on request.
 * - Retire() acknowledges a message whose outcome is now durable. */
class ClientResultReceiver
{
public:
    using DurableMarker = std::function<bool(std::string& error)>;
    ClientResultReceiver(DigiDollar::Paymaster::Manager& manager,
                         const DigiDollar::Paymaster::DirectMessage& message)
        : m_manager{manager}, m_message{message} {}
    [[noreturn]] void Reject(std::string rejection, const DurableMarker& mark = {}) const;
    void PreflightFinal(CWallet& wallet, const CTransactionRef& final_transaction,
                        FinalTransactionPresence& presence,
                        std::optional<DigiDollar::Paymaster::ExactFinalTransactionProof>* final_proof,
                        const DurableMarker& mark_rejected) const;
    void Retire() const;

private:
    void AcknowledgeRefusal(const DurableMarker& mark) const;
    DigiDollar::Paymaster::Manager& m_manager;
    const DigiDollar::Paymaster::DirectMessage& m_message;
};
std::vector<COutPoint> ProviderInputs(
    const CMutableTransaction& transaction,
    const std::vector<DigiDollar::Paymaster::ReservationRole>& roles);
bool TemplateInputsAvailable(CWallet& wallet,
                             const CMutableTransaction& transaction);
bool RejectUnavailableTemplateInputs(
    CWallet& wallet,
    PaymasterStore& store,
    DigiDollar::Paymaster::ProviderAttempt& attempt,
    const CMutableTransaction& transaction,
    int64_t now,
    bool& rejected,
    DigiDollar::Paymaster::PaymasterResult& result,
    std::string& error);
bool BuildFinalProviderResult(
    CWallet& wallet,
    const DigiDollar::Paymaster::ProviderCommitRecord& commit,
    int64_t now,
    DigiDollar::Paymaster::PaymasterResult& result,
    std::string& error);
bool InsertAndBroadcastPaymasterTransaction(CWallet& wallet,
                                            const CTransactionRef& transaction,
                                            bool& already_confirmed,
                                            std::string& error,
                                            ExactFinalBroadcastMode broadcast_mode = ExactFinalBroadcastMode::RELAY,
                                            PaymasterFinalizationFailure* failure = nullptr);
bool InsertAndBroadcastProviderCommit(
    CWallet& wallet,
    PaymasterStore& store,
    const DigiDollar::Paymaster::ProviderCommitRecord& commit,
    int64_t now,
    bool& already_confirmed,
    std::string& error,
    CTransactionRef* exact_transaction = nullptr);
ProviderCommitRecoveryResult RecoverProviderCommit(
    CWallet& wallet,
    PaymasterStore& store,
    const DigiDollar::Paymaster::ProviderCommitRecord& commit,
    int64_t now);

} // namespace wallet::paymaster_app
#endif
