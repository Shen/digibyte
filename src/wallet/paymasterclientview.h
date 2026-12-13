// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#ifndef DIGIBYTE_WALLET_PAYMASTERCLIENTVIEW_H
#define DIGIBYTE_WALLET_PAYMASTERCLIENTVIEW_H
#include <paymaster/protocol.h>
#include <paymaster/recovery.h>
#include <paymaster/reservation.h>
#include <wallet/paymasterresults.h>
#include <optional>
#include <string_view>
#include <variant>
namespace wallet {
class CWallet;
class PaymasterStore;
namespace paymaster_app {
using ClientSessionLookup = std::variant<std::string, uint256>;
/** False means confirmed absence; unreadable/unsupported records throw. */
bool FindClientSession(const ClientSessionLookup& lookup, PaymasterStore& store,
                       DigiDollar::Paymaster::PaymentSession& session);
/** True only when no restore marker exists: a restored backup can omit a
 * session the original wallet created later. An unreadable marker proves
 * nothing. */
bool ClientSessionAbsenceProvable(const PaymasterStore& store);
/** PAYMASTER_SESSION_NOT_FOUND after a confirmed lookup miss; session_absent
 * follows ClientSessionAbsenceProvable. */
[[noreturn]] void ThrowClientSessionNotFound(const PaymasterStore& store);
/** Current derived capabilities, never authority to skip a fresh execution
 * check. An unreadable artifact fails the whole view instead of enabling an
 * unsigned cancellation or retry. */
struct ClientSessionView {
    std::optional<DigiDollar::Paymaster::ProviderAttempt> attempt;
    std::optional<DigiDollar::Paymaster::AlternativeRecoveryRecord> recovery;
    std::optional<DigiDollar::Paymaster::PaymasterResult> provider_result;
    std::optional<std::string> recipient_address;
    std::string artifact{"none"};
    int64_t observed_at{0};
    bool has_retriable_final{false};
    bool authorization_may_exist{false};
    bool requires_attention{false};
    /** Detail reads only: the session failed without ever producing payment
     * authority. Every attempt is unsigned, no artifact, recovery or provider
     * result remains and independent authorization evidence is absent. A
     * frontend may close the order on this token; it never derives it. */
    bool unsigned_closed{false};
    std::vector<std::string> allowed_actions;
};
/** One binding rule between a client session, its attempt and the persisted
 * intent: same request, session, canonical order hash, requested fee mode,
 * provider, privacy profile and reserved inputs. Replay and signature checks
 * use the live binding. Archived replay metadata retains its original inputs
 * after the session releases its reservations. */
bool ValidateClientOrderBinding(const DigiDollar::Paymaster::PaymentSession& session,
                                const DigiDollar::Paymaster::ProviderAttempt& attempt,
                                const DigiDollar::Paymaster::PaymentIntent& intent);
/** The order parameters a caller replays against durable client work. */
struct ClientOrderRequest {
    std::string request_id;
    DigiDollar::Paymaster::FeeMode mode{DigiDollar::Paymaster::FeeMode::PAYMASTER};
    DigiDollar::Paymaster::PrivacyProfile privacy{DigiDollar::Paymaster::PrivacyProfile::STANDARD};
    DigiDollar::Paymaster::SelectionMode selection{DigiDollar::Paymaster::SelectionMode::LOWEST_TOTAL_COST};
    CScript recipient_script;
    std::vector<DigiDollar::Paymaster::PaymentBatchRecipient> batch_recipients;
    CAmount requested_amount{0};
    //! Exact recipient payment fixed by the caller; otherwise derived from the
    //! requested amount and, when subtracted, the quoted service fee.
    std::optional<CAmount> recipient_payment;
    bool subtract_fee{false};
    bool send_all{false};
    CAmount fee_cap{0};
    std::optional<std::vector<COutPoint>> inputs;
    std::optional<uint256> provider_id;
    std::optional<uint256> offer_id;
};
/** Whether durable client work is the same order as a replayed request:
 * ValidateClientOrderBinding plus every material request parameter. */
bool ClientOrderMatchesRequest(const DigiDollar::Paymaster::PaymentSession& session,
                               const DigiDollar::Paymaster::ProviderAttempt& attempt,
                               const DigiDollar::Paymaster::PaymentIntent& intent,
                               const DigiDollar::Paymaster::PaymasterQuote& quote,
                               const ClientOrderRequest& request);
/** Summary mode performs bounded point reads and exposes refresh only. Full
 * unsigned evidence proofs and mutation capabilities require a detail read. */
bool LoadClientSessionView(PaymasterStore& store, const DigiDollar::Paymaster::PaymentSession& session,
                           int64_t now, ClientSessionView& view, std::string& error,
                           bool summary_only = false);
struct ClientRecoveryResult {
    std::string action;
    PaymentResult session;
    ClientSessionView view;
    std::optional<bool> queued;
    std::optional<bool> connection_pending;
    std::optional<bool> route_available;
    std::optional<bool> broadcast;
    std::optional<std::string> broadcast_error;
    std::optional<std::vector<unsigned char>> raw_transaction;
    std::optional<std::vector<unsigned char>> psbt;
    std::optional<uint256> txid;
};
ClientRecoveryResult CaptureClientSession(PaymasterStore& store, const DigiDollar::Paymaster::PaymentSession& session, std::string_view action);
bool IsActiveClientSession(const DigiDollar::Paymaster::PaymentSession& session, const ClientSessionView& view);
struct ClientSessionPageEntry {
    DigiDollar::Paymaster::PaymentSession session;
    ClientSessionView view;
};
struct ClientSessionPage {
    std::vector<ClientSessionPageEntry> entries;
    std::string next;
};
/** One bounded wallet snapshot; cursors and summaries grant no authority. */
ClientSessionPage ListClientSessionPage(CWallet& wallet, bool active_only,
    size_t limit, const std::string& after);
} // namespace paymaster_app
} // namespace wallet
#endif // DIGIBYTE_WALLET_PAYMASTERCLIENTVIEW_H
