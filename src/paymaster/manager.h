// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Node-level bounded queues, replay protection, and provider runtime coordination. */

#ifndef DIGIBYTE_PAYMASTER_MANAGER_H
#define DIGIBYTE_PAYMASTER_MANAGER_H

#include <paymaster/directory.h>
#include <paymaster/recovery.h>
#include <paymaster/wire.h>
#include <sync.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace DigiDollar::Paymaster {

static constexpr size_t MAX_DIRECT_INBOX_MESSAGES{40};
static constexpr size_t MAX_DIRECT_INBOX_BYTES{20 * 1024 * 1024};
enum class DirectAdmissionClass : uint8_t { REQUEST, RESPONSE, RECOVERY };
static constexpr std::array<size_t, 3> DIRECT_CLASS_MESSAGES{24, 8, 8};
static constexpr std::array<size_t, 3> DIRECT_CLASS_BYTES{12 * 1024 * 1024, 4 * 1024 * 1024, 4 * 1024 * 1024};
static constexpr std::array<size_t, 3> DIRECT_CLASS_TRANSPORT{128, 96, 32};
static constexpr size_t MAX_DIRECT_MESSAGES_PER_PROVIDER{8};
static constexpr size_t MAX_EXPECTED_DIRECT_RESPONSES{128};
static_assert(DIRECT_CLASS_MESSAGES[0] + DIRECT_CLASS_MESSAGES[1] + DIRECT_CLASS_MESSAGES[2] == MAX_DIRECT_INBOX_MESSAGES);
static_assert(DIRECT_CLASS_BYTES[0] + DIRECT_CLASS_BYTES[1] + DIRECT_CLASS_BYTES[2] == MAX_DIRECT_INBOX_BYTES);
static constexpr size_t MAX_DIRECT_INBOX_MESSAGES_PER_PEER{4};
static constexpr size_t MAX_DIRECT_INBOX_BYTES_PER_PEER{1024 * 1024};
static constexpr size_t MAX_DIRECT_INBOX_MESSAGES_PER_NETGROUP{4};
static constexpr size_t MAX_DIRECT_INBOX_BYTES_PER_NETGROUP{1024 * 1024};
static constexpr size_t MAX_DIRECT_INBOX_MESSAGES_PER_SESSION{2};
static constexpr size_t MAX_DIRECT_INBOX_BYTES_PER_SESSION{MAX_DIRECT_MESSAGE_BYTES};
static constexpr size_t MAX_DIRECT_REPLAY_ENTRIES{1024};
static constexpr int64_t DIRECT_REPLAY_TTL_SECONDS{10 * 60};
static constexpr int64_t PAYMASTER_RATE_WINDOW_SECONDS{60};
// One Paymaster transfer legitimately spans Capacity, quote, submit and result
// artifacts, including idempotent retries. Let one negotiated direct peer
// use the bounded netgroup allowance without forcing a reconnect in the
// middle of a short burst. Class reserves sum to the same global ceiling.
static constexpr size_t MAX_DIRECT_TRANSPORT_MESSAGES_PER_PEER{32};
static constexpr size_t MAX_DIRECT_TRANSPORT_MESSAGES_PER_NETGROUP{32};
static constexpr size_t MAX_DIRECT_TRANSPORT_MESSAGES_GLOBAL{256};
static_assert(DIRECT_CLASS_TRANSPORT[0] + DIRECT_CLASS_TRANSPORT[1] + DIRECT_CLASS_TRANSPORT[2] == MAX_DIRECT_TRANSPORT_MESSAGES_GLOBAL);
// Decoded artifacts still pass a smoother, stricter peer bucket after the
// cheap wire-level window. Keep this independent from reconnect policy.
static constexpr size_t MAX_DIRECT_PAYLOAD_MESSAGES_PER_PEER{16};
static constexpr size_t MAX_DIRECT_PAYLOAD_MESSAGES_PER_NETGROUP{32};
static constexpr size_t MAX_DIRECT_MESSAGES_PER_PROVIDER_PER_WINDOW{64};
static constexpr size_t MAX_DIRECT_MESSAGES_PER_SESSION_PER_WINDOW{16};
/** Suppress an exact retransmission on the same live direct peer briefly.
 * Status polling may race a response that is already in flight; sending the
 * same request again in that interval needlessly consumes the peer's inbound
 * transport budget. A replacement peer is deliberately not suppressed. */
static constexpr int64_t DIRECT_OUTBOUND_RETRY_DELAY_SECONDS{1};
/** Decoded direct-message token buckets use fixed-point units where one
 * complete token is DIRECT_TOKEN_BUCKET_PERIOD_SECONDS units. This permits a
 * smooth bounded refill without floating-point arithmetic. */
static constexpr uint64_t DIRECT_TOKEN_BUCKET_PERIOD_SECONDS{60};
static constexpr int64_t DIRECT_TOKEN_BUCKET_TTL_SECONDS{10 * 60};
static constexpr size_t MAX_DIRECT_PEER_TOKEN_BUCKETS{256};
static constexpr size_t MAX_DIRECT_NETGROUP_TOKEN_BUCKETS{256};
static constexpr size_t MAX_DIRECT_PROVIDER_TOKEN_BUCKETS{256};
static constexpr size_t MAX_DIRECT_SESSION_TOKEN_BUCKETS{1024};
// GETPMASTERS can legitimately return a 16-entry directory batch over one
// negotiated peer. Keep the cheap pre-deserialization peer window large
// enough for that protocol maximum; provider identity limits below still stop
// one signer from monopolizing the expensive validation path.
static constexpr size_t MAX_ANNOUNCEMENTS_PER_PEER_PER_WINDOW{16};
static constexpr size_t MAX_ANNOUNCEMENTS_PER_NETGROUP_PER_WINDOW{16};
// The shared windows are charged only after the identity signature verified,
// so unsigned garbage cannot exhaust them. Fresh identities cost nothing to
// create; renewals of an identity already listed have their own window, so a
// flood of new identities cannot starve the providers a node already knows.
static constexpr size_t MAX_ANNOUNCEMENTS_GLOBAL_PER_WINDOW{128};
static constexpr size_t MAX_ANNOUNCEMENT_RENEWALS_GLOBAL_PER_WINDOW{256};
static constexpr size_t MAX_ANNOUNCEMENTS_PER_PROVIDER_PER_WINDOW{4};
// Gossip reaches the network through a bounded random fan-out plus periodic
// GETPMASTERS pulls. Every PMANNOUNCE sent to one peer, relayed or answering
// GETPMASTERS, shares this per-peer byte budget per rate window, so admitted
// announcements cannot be amplified across all ordinary connections.
static constexpr size_t MAX_ANNOUNCEMENT_RELAY_PEERS{8};
static constexpr uint64_t MAX_ANNOUNCEMENT_BYTES_PER_PEER_PER_WINDOW{256 * 1024};
static constexpr size_t MAX_PENDING_ANNOUNCEMENT_RELAYS{8};

using DirectPayload = std::variant<PaymasterCapacityRequest,
                                   PaymasterCapacityProof,
                                   PaymasterQuoteRequest,
                                   PaymasterQuoteResponse,
                                   PaymasterSubmit,
                                   PaymasterResultMessage,
                                   AlternativeRecoveryRequest,
                                   AlternativeRecoveryResponse,
                                   AlternativeRecoverySubmit,
                                   AlternativeRecoveryResultMessage,
                                   ProviderFirstSignatureRequest,
                                   ProviderFirstSignatureResponse>;

enum class DirectEnqueueResult : uint8_t {
    ACCEPTED,
    DUPLICATE,
    CONFLICT,
    FULL,
    RATE_LIMITED,
    INVALID,
    DISABLED,
};

/** Ephemeral state of one wallet's provider worker. Persistent runtime
 * preferences live in ProviderSettings; no passphrase or peer metadata is
 * retained here. */
enum class ProviderServiceState : uint8_t {
    STOPPED,
    WAITING_FOR_UNLOCK,
    WAITING_FOR_READINESS,
    WAITING_FOR_MAINTENANCE_APPROVAL,
    REPLENISHING_LIQUIDITY,
    WAITING_FOR_LIQUIDITY_CONFIRMATION,
    ACTIVE,
    MANUAL,
    DRAIN_ONLY,
    FAULT,
};

struct ProviderServiceStatus {
    ProviderServiceState state{ProviderServiceState::STOPPED};
    std::string last_error;
};

/** Read-only provider-addressed queue depth for operator status displays.
 * Counts are process-local and contain no peer or network identity data. */
struct ProviderQueueStatus {
    size_t waiting_requests{0};
    size_t waiting_submits{0};
};

/** Network admission policy for an already decoded direct message. An exact
 * semantic retry is benign even when the manager suppressed a concurrently
 * queued copy; every other non-accepting result must close the direct channel.
 */
constexpr bool IsBenignDirectEnqueueResult(DirectEnqueueResult result) noexcept
{
    return result == DirectEnqueueResult::ACCEPTED ||
           result == DirectEnqueueResult::DUPLICATE;
}

struct DirectMessage {
    int64_t peer_id{-1};
    uint256 message_id;
    int64_t received_at{0};
    size_t serialized_size{0};
    DirectPayload payload;
    /** Process-local keyed group used only for in-memory admission/fairness. */
    std::optional<uint64_t> keyed_netgroup;
    /** Process-independent NetGroupManager::GetGroup() bytes. This is
     * transient and must be wallet-HMACed before durable use. */
    std::vector<unsigned char> canonical_netgroup;
    /** Monotonic queue incarnation. This prevents an old RAII scope from
     * releasing a newly enqueued exact replay with the same content hash. */
    uint64_t queue_sequence{0};
    DirectAdmissionClass admission{DirectAdmissionClass::REQUEST};
    /** A wallet authenticated this result against its own durable request.
     * Keep it within the existing inbox quotas until explicit consumption. */
    bool retained_result{false};
    /** Trusted local transport observation at authenticated enqueue. Unknown
     * is not proof of clearnet; this survives removal of the live CNode. */
    std::optional<bool> arrived_via_onion;
    /** A network reply matched a locally queued request before wallet reads.
     * This only preserves bounded inbox evidence; the wallet must separately
     * authenticate its signature and durable financial authority. */
    bool quarantined_result{false};
};

struct OutboundDirectMessage {
    int64_t peer_id{-1};
    uint256 message_id;
    int64_t enqueued_at{0};
    size_t serialized_size{0};
    DirectPayload payload;
};

class Manager;

/** Exception-safe ownership of one Peek* lease set. The messages stay queued
 * while this object is alive; destroying or explicitly releasing the scope
 * drops only this scope's lease references. Acknowledging or consuming a
 * message remains terminal and makes the later scope cleanup a no-op. */
class DirectMessageLease final
{
public:
    DirectMessageLease(const DirectMessageLease&) = delete;
    DirectMessageLease& operator=(const DirectMessageLease&) = delete;
    DirectMessageLease(DirectMessageLease&& other) noexcept;
    DirectMessageLease& operator=(DirectMessageLease&& other) noexcept;
    ~DirectMessageLease();

    const std::vector<DirectMessage>& Messages() const noexcept
    {
        return m_messages;
    }
    void Release() noexcept;

private:
    friend class Manager;
    DirectMessageLease(Manager& manager,
                       std::vector<DirectMessage>&& messages) noexcept;

    Manager* m_manager;
    std::vector<DirectMessage> m_messages;
};

/** Give a wallet-local stop priority over new provider work. Registration is
 * immediate; the existing owner must still finish before TryAcquire succeeds.
 * The scope must cover persistent pause and runtime stop. Destruction removes
 * only this request, including on failure/timeout; it never releases another
 * work owner's slot. No wallet lock or identity read is needed to register.
 * Manager must outlive the guard, as it does for provider work/message leases. */
class ProviderStopGuard final
{
public:
    ProviderStopGuard(Manager& manager, const std::string& wallet_name);
    ProviderStopGuard(const ProviderStopGuard&) = delete;
    ProviderStopGuard& operator=(const ProviderStopGuard&) = delete;
    ~ProviderStopGuard();
    bool Requested() const noexcept { return m_requested; }
    bool Acquired() const noexcept { return m_acquired; }
    bool TryAcquire();

private:
    Manager& m_manager;
    const std::string m_wallet_name;
    bool m_requested{false};
    bool m_acquired{false};
};

class Manager
{
public:
    explicit Manager(bool enabled) : m_enabled{enabled} {}

    bool Enabled() const { return m_enabled.load(); }
    void SetEnabled(bool enabled)
    {
        m_enabled.store(enabled);
        if (!enabled) {
            m_directory.Clear();
            ClearDirectMessages();
            LOCK(m_provider_mutex);
            m_running_providers.clear();
            m_requested_provider_starts.clear();
            m_provider_stop_holds.clear();
            m_provider_work.clear();
            m_provider_service_status.clear();
            // Outstanding stop guards retain their priority until destruction,
            // including across a disable/enable cycle. They own their cleanup.
        }
    }

    Directory& GetDirectory() { return m_directory; }
    const Directory& GetDirectory() const { return m_directory; }

    /** Consume a cheap transport-level admission token before deserializing or
     * cryptographically validating a direct message. keyed_netgroup is the
     * process-local CNode netgroup identifier, never a raw or persisted IP.
     */
    bool AdmitDirectTransport(int64_t peer_id, uint64_t keyed_netgroup, int64_t now,
                              DirectAdmissionClass admission = DirectAdmissionClass::REQUEST);
    /** Network-only routing gate: requests must target a running (including
     * draining/manual) provider; responses must match a locally queued request
     * on this exact socket, session, provider and protocol phase. */
    bool CanReceiveDirectMessage(int64_t peer_id, const DirectPayload& payload,
                                 DirectAdmissionClass admission, int64_t now);
    void ForgetDirectPeer(int64_t peer_id);
    /** Bounded, process-local channel proofs contain no financial authority.
     * Callers supply monotonic milliseconds. Disconnect drops queued work;
     * a signer finishing later cannot resurrect the peer's request. */
    bool QueueChannelChallenge(int64_t peer_id, const ChannelChallenge& challenge, int64_t now);
    bool HasChannelChallenges(const PaymasterId& provider_id, int64_t now);
    std::vector<std::pair<int64_t, ChannelChallenge>> TakeChannelChallenges(
        const PaymasterId& provider_id, size_t maximum, int64_t now);
    bool QueueChannelProof(int64_t peer_id, const ChannelProof& proof, int64_t now);
    /** Return a taken challenge that could not be signed so a later service
     * tick retries it before its handshake deadline. */
    void ReleaseChannelChallenge(int64_t peer_id, const ChannelChallenge& challenge);
    std::optional<ChannelProof> TakeChannelProof(int64_t peer_id, int64_t now);
    DirectEnqueueResult EnqueueNetworkDirectMessage(
        int64_t peer_id, const uint256& message_id, size_t serialized_size,
        DirectPayload payload, int64_t now, uint64_t keyed_netgroup,
        std::vector<unsigned char> canonical_netgroup, DirectAdmissionClass admission);
    /** The authenticated network adapter must already have checked its channel.
     * Expected final replies are quarantined within ordinary inbox quotas before
     * any wallet read. Quarantine is evidence preservation, not acceptance of a
     * result signature, transaction or financial authorization. */
    DirectEnqueueResult EnqueueNetworkDirectMessage(
        int64_t peer_id, const uint256& message_id, size_t serialized_size,
        DirectPayload payload, int64_t now, uint64_t keyed_netgroup,
        std::vector<unsigned char> canonical_netgroup, DirectAdmissionClass admission,
        std::optional<bool> arrived_via_onion);
    /** Apply the per-peer and per-netgroup discovery flood limits before the
     * announcement signature is verified. These limits charge only the sender.
     */
    bool AdmitAnnouncementTransport(int64_t peer_id, uint64_t keyed_netgroup, int64_t now);
    /** Charge the per-provider and shared windows for an announcement whose
     * identity signature verified, before the expensive admission-proof work.
     * `renewal` selects the window for identities already in the directory.
     */
    bool AdmitAnnouncementProvider(const PaymasterId& provider_id, bool renewal, int64_t now);
    /** Hand a locally published announcement to the network message thread.
     * Wallet code never pushes PMANNOUNCE itself: the peer manager applies the
     * same negotiated-peer filter, fan-out and byte budget as for relays. The
     * queue keeps the newest MAX_PENDING_ANNOUNCEMENT_RELAYS entries. */
    void QueueAnnouncementRelay(const Announcement& announcement);
    std::vector<Announcement> TakeAnnouncementRelays();
    /** Apply the wallet-configured quote-request ceiling after the target
     * provider is known but before chainstate, signature, or UTXO work. The
     * keyed netgroup is process-local and is never persisted as an address. */
    bool AdmitProviderQuoteRequest(const PaymasterId& provider_id,
                                   uint64_t keyed_netgroup,
                                   uint32_t maximum_per_minute,
                                   int64_t now);

    /** Low-level queue primitive for already routed, shape-validated work.
     * Network callers must use EnqueueNetworkDirectMessage so a peer cannot
     * choose its own reply reserve or an unserved provider. Secrets remain
     * only in memory and are never logged here.
     */
    bool EnqueueDirectMessage(int64_t peer_id,
                              const uint256& message_id,
                              size_t serialized_size,
                              DirectPayload payload,
                              int64_t now,
                              std::optional<uint64_t> keyed_netgroup = std::nullopt,
                              std::vector<unsigned char> canonical_netgroup = {});
    /** Return the exact replay/queue outcome. Exact retries never add a second
     * concurrently queued message, but may be delivered again after the first
     * copy was consumed so durable handlers can reproduce their response. A
     * different message occupying the same protocol slot is admitted once,
     * remains available to the durable handler as equivocation evidence, and
     * returns CONFLICT so the network layer still closes the direct channel.
     * Redelivered retries and retained conflicts remain subject to every
     * admission bucket. */
    DirectEnqueueResult EnqueueDirectMessageResult(int64_t peer_id,
                                                   const uint256& message_id,
                                                   size_t serialized_size,
                                                   DirectPayload payload,
                                                   int64_t now,
                                                   std::optional<uint64_t> keyed_netgroup = std::nullopt,
                                                   std::vector<unsigned char> canonical_netgroup = {},
                                                   DirectAdmissionClass admission = DirectAdmissionClass::REQUEST);
    DirectEnqueueResult EnqueueDirectMessageResult(int64_t peer_id, const uint256& message_id,
        size_t serialized_size, DirectPayload payload, int64_t now,
        std::optional<uint64_t> keyed_netgroup, std::vector<unsigned char> canonical_netgroup,
        DirectAdmissionClass admission, std::optional<bool> arrived_via_onion);
    std::vector<DirectMessage> TakeDirectMessages(size_t maximum);
    /** Remove only capacity requests addressed to one provider identity. */
    std::vector<DirectMessage> TakeCapacityRequests(const PaymasterId& provider_id,
                                                    size_t maximum);
    /** Lease provider-addressed capacity requests without removing them. */
    DirectMessageLease LeaseCapacityRequests(const PaymasterId& provider_id,
                                              size_t maximum);
    /** Remove only capacity proofs for the exact selected provider/client
     * nonce pair. Other wallets and concurrent handshakes remain queued. */
    std::vector<DirectMessage> TakeCapacityProofs(const PaymasterId& provider_id,
                                                  const uint256& client_nonce,
                                                  size_t maximum);
    /** Return a stable fair selection of capacity proofs without removing them
     * or advancing the shared fairness cursors. Observation is unleased by
     * default. Production consumers that cross a durable boundary must use
     * LeaseCapacityProofs(); lease=true is retained only as its low-level
     * implementation hook. The returned message ids are acknowledgement
     * tokens.
     */
    std::vector<DirectMessage> PeekCapacityProofs(const PaymasterId& provider_id,
                                                  const uint256& client_nonce,
                                                  size_t maximum,
                                                  bool lease = false);
    /** Return capacity proofs together with an exception-safe prune lease. */
    DirectMessageLease LeaseCapacityProofs(const PaymasterId& provider_id,
                                           const uint256& client_nonce,
                                           size_t maximum);
    /** Remove only quote responses belonging to the exact client attempt.
     * Multiple attempts can use the same provider inside one session, so the
     * signed intent hash is part of this ownership filter. */
    std::vector<DirectMessage> TakeQuoteResponses(const std::string& request_id,
                                                  const uint256& session_id,
                                                  const PaymasterId& provider_id,
                                                  const uint256& intent_hash,
                                                  size_t maximum);
    /** Return a stable fair selection of quote responses without removing them
     * or advancing the shared fairness cursors. See PeekCapacityProofs() for
     * observation semantics; durable consumers use LeaseQuoteResponses().
     */
    std::vector<DirectMessage> PeekQuoteResponses(const std::string& request_id,
                                                  const uint256& session_id,
                                                  const PaymasterId& provider_id,
                                                  const uint256& intent_hash,
                                                  size_t maximum,
                                                  bool lease = false);
    /** Return quote responses together with an exception-safe prune lease. */
    DirectMessageLease LeaseQuoteResponses(const std::string& request_id,
                                           const uint256& session_id,
                                           const PaymasterId& provider_id,
                                           const uint256& intent_hash,
                                           size_t maximum);
    /** Remove only quote requests addressed to one running provider wallet. */
    std::vector<DirectMessage> TakeQuoteRequests(const PaymasterId& provider_id,
                                                 size_t maximum);
    DirectMessageLease LeaseQuoteRequests(const PaymasterId& provider_id,
                                           size_t maximum);
    /** Dispatch one eligible capacity/recovery/quote request in provider-local
     * round-robin order. Fresh capacity can be excluded while continuations
     * remain eligible. A lease advances independent type/group/session cursors
     * even when local failure or admission throttling retains the message.
     * Call under the provider work guard; type-specific leases only observe. */
    DirectMessageLease LeaseProviderRequest(const PaymasterId& provider_id,
                                            bool allow_capacity);
    std::vector<DirectMessage> TakeSubmits(const PaymasterId& provider_id,
                                           size_t maximum);
    DirectMessageLease LeaseSubmits(const PaymasterId& provider_id,
                                    size_t maximum);
    /** Dispatch at most one normal or recovery submit, alternating types when
     * both are queued. A successful lease advances type/group/session cursors
     * even if a local failure retains the message. Call under the provider work guard;
     * observation-only callers use the stable type-specific leases above/below. */
    DirectMessageLease LeaseProviderSubmit(const PaymasterId& provider_id);
    DirectMessageLease LeaseProviderFirstSignatureResponses(const std::string& request_id,
        const uint256& session_id, const PaymasterId& provider_id, size_t maximum);
    std::vector<DirectMessage> TakeResults(const std::string& request_id,
                                           const uint256& session_id,
                                           const PaymasterId& provider_id,
                                           size_t maximum);
    /** Protect results during this processing scope. Authenticated results can
     * be retained across failed scopes with RetainAuthenticatedResult(). */
    DirectMessageLease LeaseResults(const std::string& request_id,
                                     const uint256& session_id,
                                     const PaymasterId& provider_id,
                                     size_t maximum);
    std::vector<DirectMessage> TakeRecoveryRequests(
        const PaymasterId& provider_id, size_t maximum);
    DirectMessageLease LeaseRecoveryRequests(const PaymasterId& provider_id,
                                              size_t maximum);
    /** Protect recovery quotes until their durable acceptance. Local failures
     * release only the lease; consumers acknowledge permanent peer defects. */
    DirectMessageLease LeaseRecoveryResponses(
        const std::string& request_id, const uint256& session_id,
        const PaymasterId& provider_id, size_t maximum);
    std::vector<DirectMessage> TakeRecoverySubmits(
        const PaymasterId& provider_id, size_t maximum);
    DirectMessageLease LeaseRecoverySubmits(const PaymasterId& provider_id,
                                             size_t maximum);
    std::vector<DirectMessage> TakeRecoveryResults(
        const std::string& request_id, const uint256& session_id,
        const PaymasterId& provider_id, size_t maximum);
    DirectMessageLease LeaseRecoveryResults(
        const std::string& request_id, const uint256& session_id,
        const PaymasterId& provider_id, size_t maximum);
    /** After verifying the expected provider's signed result and durable
     * request/commit binding, retain its exact leased queue incarnation across
     * local failures. It still consumes all normal inbox/count/byte quotas and
     * is removed by acknowledgement, consumption or manager shutdown. This
     * grants no financial authority and never extends unsolicited messages. */
    bool RetainAuthenticatedResult(const DirectMessage& message);
    /** True if this route accepted the message or already has it queued or in flight. */
    bool QueueOutboundDirectMessage(int64_t peer_id,
                                    const uint256& message_id,
                                    size_t serialized_size,
                                    DirectPayload payload,
                                    int64_t now);
    bool QueueCapacityRequest(int64_t peer_id,
                              const uint256& message_id,
                              size_t serialized_size,
                              PaymasterCapacityRequest request,
                              int64_t now);
    bool QueueCapacityProof(int64_t peer_id,
                            const uint256& message_id,
                            size_t serialized_size,
                            PaymasterCapacityProof proof,
                            int64_t now);
    std::vector<OutboundDirectMessage> TakeOutboundDirectMessages(
        int64_t peer_id,
        size_t maximum,
        int64_t now);
    /** Remove expired inbound and outbound direct messages using the supplied
     * observation time. The caller must first let every loaded wallet scan
     * signed evidence candidates. Queue byte accounting, replay state and
     * fairness cursors are updated under the direct-message lock. */
    void PruneDirectMessages(int64_t now);
    /** On an incomplete evidence scan, expire unrelated transport data while
     * retaining signed candidates for the next wallet pass. Leased and retained
     * final results remain protected in either mode. */
    void PruneDirectMessages(int64_t now, bool retain_equivocation_candidates);
    void ClearDirectMessages();
    /** Atomically remove exactly the currently queued inbound messages whose
     * content hashes are listed. If any id is null, duplicated, or absent, no
     * message is removed and false is returned.
     */
    bool AcknowledgeDirectMessages(const std::vector<uint256>& message_ids);
    /** Idempotently remove every listed inbound message that is still queued.
     * Missing ids are accepted so two durable consumers, or a concurrent TTL
     * prune, cannot turn an already committed result into a retry failure.
     * Null or duplicated ids remain invalid and remove nothing.
     */
    bool AcknowledgeDirectMessagesIfPresent(
        const std::vector<uint256>& message_ids);
    bool HasDirectMessages() const;
    /** Return whether the inbound queue contains a signed artifact that can
     * conflict with a wallet-persisted Capacity proof or quote response.
     */
    bool HasEquivocationCandidates() const;
    size_t DirectMessageCount() const;
    size_t OutboundDirectMessageCount() const;
    bool HasOutboundDirectMessage(int64_t peer_id, const uint256& message_id) const;

    /** Provider runtime state is intentionally ephemeral. Persistent
     * enablement and policy remain owned by the provider wallet. */
    bool StartProvider(const std::string& wallet_name, const PaymasterId& provider_id);
    /** Atomically turn a caller-owned provider-work slot into the running
     * state while retaining that slot. The caller releases it only after
     * service status and announcement publication are complete, so disable
     * cannot split the start transition. */
    bool CompleteProviderStart(const std::string& wallet_name,
                               const PaymasterId& provider_id);
    void StopProvider(const std::string& wallet_name);
    /** An operator stop holds for this wallet load: saved autostart must not
     * restart the provider until an explicit start or a wallet reload. */
    void HoldProviderStopped(const std::string& wallet_name);
    void ReleaseProviderStopHold(const std::string& wallet_name);
    bool IsProviderStopHeld(const std::string& wallet_name) const;
    /** One-shot intent for this wallet load; requires a work guard and never
     * changes persistent autostart or financial authority. */
    bool RequestProviderStart(const std::string& wallet_name, const PaymasterId& provider_id);
    bool HasRequestedProviderStart(const std::string& wallet_name, const PaymasterId& provider_id) const;
    bool IsProviderRunning(const std::string& wallet_name,
                           const PaymasterId& provider_id) const;
    size_t RunningProviderCount() const;
    /** Serialize wallet-local provider work across the scheduler and expert
     * RPCs. Callers that operate only while stopped (for example releasing a
     * carrier slot) may explicitly waive the runtime requirement. A pending
     * stop still blocks both forms; only its stop guard may acquire next. */
    bool TryBeginProviderWork(const std::string& wallet_name,
                              const PaymasterId& provider_id,
                              bool require_running = true);
    void EndProviderWork(const std::string& wallet_name);
    void SetProviderServiceStatus(const std::string& wallet_name,
                                  ProviderServiceState state,
                                  std::string last_error = {});
    ProviderServiceStatus GetProviderServiceStatus(
        const std::string& wallet_name) const;
    ProviderQueueStatus GetProviderQueueStatus(
        const PaymasterId& provider_id) const;

private:
    friend class DirectMessageLease;
    friend class ProviderStopGuard;
    using RateWindow = std::deque<int64_t>;

    //! Whether some loaded wallet currently runs this provider identity.
    bool IsAnyProviderRunning(const PaymasterId& provider_id) const EXCLUSIVE_LOCKS_REQUIRED(!m_provider_mutex);

    struct TokenBucket {
        uint64_t available_units{0};
        int64_t last_refill{0};
        int64_t last_access{0};
    };

    struct DirectReplayRecord {
        uint256 message_id;
        int64_t expires_at{0};
    };

    DirectEnqueueResult EnqueueDirectMessageInternal(int64_t peer_id,
        const uint256& message_id, size_t serialized_size, DirectPayload payload,
        int64_t now, std::optional<uint64_t> keyed_netgroup,
        std::vector<unsigned char> canonical_netgroup, DirectAdmissionClass admission,
        std::optional<bool> arrived_via_onion, bool require_expected_response);

    void PruneReplays(int64_t now, bool retain_equivocation_candidates)
        EXCLUSIVE_LOCKS_REQUIRED(m_direct_mutex);
    void PruneInboundMessages(int64_t now,
                              bool retain_equivocation_candidates)
        EXCLUSIVE_LOCKS_REQUIRED(m_direct_mutex);
    void PruneOutboundMessages(int64_t now)
        EXCLUSIVE_LOCKS_REQUIRED(m_direct_mutex);
    bool AcknowledgeDirectMessagesInternal(
        const std::vector<uint256>& message_ids,
        bool allow_absent);
    void ReleaseDirectMessageLeases(
        const std::vector<DirectMessage>& messages) noexcept;
    bool AdmitDirectPayload(int64_t peer_id,
                            std::optional<uint64_t> keyed_netgroup,
                            const DirectPayload& payload,
                            int64_t now, DirectAdmissionClass admission);
    void PruneExpectedResponses(int64_t now) EXCLUSIVE_LOCKS_REQUIRED(m_direct_mutex);
    int64_t PruneRateWindows(int64_t now) EXCLUSIVE_LOCKS_REQUIRED(m_rate_mutex);
    void ClearRateLimits();

    std::atomic<bool> m_enabled;
    Directory m_directory;
    mutable Mutex m_direct_mutex;
    struct ChannelExchange {
        ChannelChallenge challenge;
        int64_t created_at;
        bool leased{false};
        std::optional<ChannelProof> proof;
    };
    void PruneChannelExchanges(int64_t now) EXCLUSIVE_LOCKS_REQUIRED(m_direct_mutex);
    std::deque<DirectMessage> m_direct_messages GUARDED_BY(m_direct_mutex);
    // Multiple RPC scopes may inspect the same stable candidate concurrently.
    // Pruning is allowed only after every scope has released its reference.
    // The pair is (queue incarnation, reference count).
    std::map<uint256, std::pair<uint64_t, size_t>> m_leased_direct_ids GUARDED_BY(m_direct_mutex);
    uint64_t m_next_direct_sequence GUARDED_BY(m_direct_mutex){0};
    // Replay identity is derived from the protocol session rather than the
    // short-lived peer id, so reconnecting cannot bypass idempotency checks.
    std::map<uint256, DirectReplayRecord> m_direct_replays GUARDED_BY(m_direct_mutex);
    size_t m_direct_bytes GUARDED_BY(m_direct_mutex){0};
    // Direct work rotates first between netgroups and then between semantic
    // protocol sessions inside the selected netgroup. The session cursor is
    // independent of peer ids so reconnecting cannot gain scheduling priority.
    std::optional<uint64_t> m_last_inbound_group GUARDED_BY(m_direct_mutex);
    std::map<uint64_t, uint256> m_last_inbound_session_by_group GUARDED_BY(m_direct_mutex);
    std::deque<OutboundDirectMessage> m_outbound_direct_messages GUARDED_BY(m_direct_mutex);
    std::set<std::pair<int64_t, uint256>> m_outbound_direct_ids GUARDED_BY(m_direct_mutex);
    std::map<std::pair<int64_t, uint256>, int64_t> m_recent_outbound_direct_ids GUARDED_BY(m_direct_mutex);
    size_t m_outbound_direct_bytes GUARDED_BY(m_direct_mutex){0};
    mutable Mutex m_rate_mutex;
    int64_t m_rate_high_water GUARDED_BY(m_rate_mutex){0};
    // Partition raw and decoded quotas together, including provider/session
    // buckets, so incoming requests cannot poison reply admission.
    struct DirectRates {
        RateWindow transport_events;
        std::map<int64_t, RateWindow> peer_events;
        std::map<uint64_t, RateWindow> netgroup_events;
        std::map<int64_t, TokenBucket> peer_buckets;
        std::map<uint64_t, TokenBucket> netgroup_buckets;
        std::map<PaymasterId, TokenBucket> provider_buckets;
        std::map<uint256, TokenBucket> session_buckets;
    };
    std::array<DirectRates, 3> m_direct_rates GUARDED_BY(m_rate_mutex);
    // Only local requests create reply bindings. Peer finalization removes
    // these transient bindings without discarding queued signed evidence.
    using ExpectedResponseKey = std::tuple<int64_t, uint256, size_t>;
    std::map<ExpectedResponseKey, int64_t> m_expected_responses GUARDED_BY(m_direct_mutex);
    RateWindow m_announcement_new_identity_events GUARDED_BY(m_rate_mutex);
    RateWindow m_announcement_renewal_events GUARDED_BY(m_rate_mutex);
    std::map<int64_t, RateWindow> m_announcement_peer_events GUARDED_BY(m_rate_mutex);
    std::map<uint64_t, RateWindow> m_announcement_netgroup_events GUARDED_BY(m_rate_mutex);
    std::map<PaymasterId, RateWindow> m_announcement_provider_events GUARDED_BY(m_rate_mutex);
    std::map<std::pair<PaymasterId, uint64_t>, RateWindow> m_provider_quote_netgroup_events GUARDED_BY(m_rate_mutex);
    Mutex m_announcement_relay_mutex;
    std::deque<Announcement> m_announcement_relays GUARDED_BY(m_announcement_relay_mutex);
    mutable Mutex m_provider_mutex;
    std::map<std::string, PaymasterId> m_running_providers GUARDED_BY(m_provider_mutex);
    std::map<std::string, PaymasterId> m_requested_provider_starts GUARDED_BY(m_provider_mutex);
    std::set<std::string> m_provider_stop_holds GUARDED_BY(m_provider_mutex);
    /** Provider work ownership is bound to both wallet and identity. A caller
     * holding a wallet slot must not complete a start for another provider. */
    std::map<std::string, PaymasterId> m_provider_work GUARDED_BY(m_provider_mutex);
    std::map<std::string, ProviderServiceStatus> m_provider_service_status GUARDED_BY(m_provider_mutex);
    std::map<int64_t, ChannelExchange> m_channel_exchanges GUARDED_BY(m_direct_mutex);
    std::map<std::string, const ProviderStopGuard*> m_provider_stop_requests GUARDED_BY(m_provider_mutex);
    struct DispatchFairnessCursor {
        std::optional<uint64_t> last_group;
        std::map<uint64_t, uint256> last_session_by_group;
    };
    template <size_t TypeCount>
    struct ProviderDispatchCursor {
        size_t last_type{TypeCount - 1};
        std::array<DispatchFairnessCursor, TypeCount> by_type;
    };
    // Ephemeral dispatch cursors, bounded by queued providers/groups and pruned
    // before selection. Separate types cannot reset each other's fair rotation.
    // Never authorizes, acknowledges or persists a payment.
    std::map<PaymasterId, ProviderDispatchCursor<3>> m_submit_dispatch_cursors GUARDED_BY(m_direct_mutex);
    std::map<PaymasterId, ProviderDispatchCursor<3>> m_request_dispatch_cursors GUARDED_BY(m_direct_mutex);
};

} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_MANAGER_H
