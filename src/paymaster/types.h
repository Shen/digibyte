// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Strong integer types and bounded arithmetic shared by Paymaster. */

#ifndef DIGIBYTE_PAYMASTER_TYPES_H
#define DIGIBYTE_PAYMASTER_TYPES_H

#include <script/script.h>
#include <serialize.h>
#include <uint256.h>

#include <cstddef>
#include <cstdint>
#include <ios>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

class CService;

namespace DigiDollar::Paymaster {

static constexpr size_t MAX_PAYMASTER_DISPLAY_NAME_BYTES{32};

/** Preserve vector wire bytes while rejecting a domain count before any
 * element allocation. Envelope validation still checks shape and authority. */
template <size_t Limit>
struct BoundedVectorFormatter {
    template <typename Stream, typename V>
    void Unser(Stream& stream, V& values)
    {
        values.clear();
        const auto size = ReadCompactSize(stream);
        if (size > Limit) throw std::ios_base::failure("Paymaster vector count exceeds limit");
        if constexpr (std::is_same_v<typename V::value_type, unsigned char>) {
            values.resize(size);
            stream.read(AsWritableBytes(Span{values}));
            return;
        }
        values.reserve(size);
        for (size_t i{0}; i < size; ++i) {
            values.emplace_back();
            ::Unserialize(stream, values.back());
        }
    }
    template <typename Stream, typename V>
    void Ser(Stream& stream, const V& values) { ::Serialize(stream, values); }
};

// Version 2 makes the provider-authenticated capacity handshake mandatory
// before payment intents or restricted capabilities may be disclosed.
// Version 3 adds the authenticated alternative-provider recovery exchange.
// Version 4 binds the selected funding model and the exact carrier role into
// the pre-intent capacity exchange. A v4 quote may therefore use neither
// fewer nor different provider resources than its validated snapshot.
// Version 5 binds the complete local client order (canonical request,
// requested fee mode, privacy profile, and provider-selection mode) into the
// signed payment intent and every derived authorization artifact. Version 6
// adds the provider's maximum user-paid service fee to signed announcements.
// Recovery messages are never downgraded to the regular quote flow.
static constexpr uint16_t PROTOCOL_VERSION{6};
/** V6 changes signed announcements, but retains the complete V5 direct-payment
 * layouts. Preserve original signed artifacts and replay barriers after upgrade;
 * pre-V5 messages lack the full client-order binding and remain unsupported.
 * Discovery announcements and direct-channel negotiation still require V6.
 */
static constexpr uint16_t LEGACY_DIRECT_PROTOCOL_VERSION{5};
/** Provider-first messages bind a different authorization sequence. Legacy
 * Direct handlers must never accept this version for financial messages. */
static constexpr uint16_t PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION{7};
static constexpr uint16_t MERCHANT_VOUCHER_DIRECT_PROTOCOL_VERSION{8};
static constexpr uint16_t SPONSORED_BATCH_DIRECT_PROTOCOL_VERSION{9};
static constexpr uint16_t MERCHANT_BATCH_DIRECT_PROTOCOL_VERSION{10};
static constexpr uint16_t USER_FIRST_BATCH_DIRECT_VERSION{11};
static constexpr uint16_t PROVIDER_FIRST_BATCH_DIRECT_VERSION{12};
static constexpr uint16_t MERCHANT_INVOICE_BATCH_DIRECT_VERSION{13};

enum class CollaborativeSigningOrder : uint8_t {
    USER_FIRST,
    PROVIDER_FIRST,
};

/** Canonical UUID length; bound decoding before any string allocation. */
static constexpr size_t MAX_REQUEST_ID_LENGTH{36};

constexpr bool IsSupportedDirectProtocolVersion(uint16_t version)
{
    return version == LEGACY_DIRECT_PROTOCOL_VERSION || version == PROTOCOL_VERSION;
}

constexpr bool IsMerchantVoucherDirectProtocolVersion(uint16_t version)
{
    return version == MERCHANT_VOUCHER_DIRECT_PROTOCOL_VERSION || version == MERCHANT_BATCH_DIRECT_PROTOCOL_VERSION || version == MERCHANT_INVOICE_BATCH_DIRECT_VERSION;
}

constexpr bool IsRegtestOnlyDirectProtocolVersion(uint16_t version)
{
    return version == MERCHANT_BATCH_DIRECT_PROTOCOL_VERSION || version == SPONSORED_BATCH_DIRECT_PROTOCOL_VERSION;
}

/** SENDPMASTERS capability used by the outbound half of a short-lived
 * paymaster connection. The accepting peer uses it to classify its locally
 * INBOUND half as the same isolated direct channel.
 */
static constexpr uint32_t CAP_DIRECT_CONNECTION{1U << 0};
/** Mandatory for new direct connections, including reconnect/recovery. This
 * changes transport negotiation only; retained V5/V6 financial artifacts keep
 * their original serialization and signature hashes. */
static constexpr uint32_t CAP_CHANNEL_AUTH{1U << 1};
/** Provider-first capability in signed Announcement::capability_flags. */
static constexpr uint32_t ANNOUNCEMENT_CAP_PROVIDER_FIRST{1U << 0};
static constexpr uint32_t ANNOUNCEMENT_CAP_MERCHANT_VOUCHER{1U << 1};
static constexpr uint32_t ANNOUNCEMENT_CAP_CANONICAL_BATCH{1U << 2};
static constexpr uint32_t MAX_RATE_BPS{10000};
static constexpr int64_t MAX_DD_OUTPUT_CENTS{10000000};
inline constexpr size_t MAX_PAYMENT_BATCH_RECIPIENTS{32};
static constexpr int64_t ANNOUNCEMENT_TTL_SECONDS{600};
static constexpr int64_t DEFAULT_QUOTE_TTL_SECONDS{60};
static constexpr int64_t DEFAULT_RETRY_SECONDS{24 * 60 * 60};
static constexpr int64_t MAX_PEER_CLOCK_SKEW_SECONDS{60};
static constexpr int DEFAULT_REORG_SAFETY_DEPTH{240};

/** Return whether later is more than max_delta seconds after earlier without
 * overflowing for untrusted timestamps near the int64_t limits.
 */
constexpr bool TimeDeltaExceeds(int64_t later, int64_t earlier, int64_t max_delta)
{
    if (later <= earlier) return false;
    if (max_delta < 0) return true;
    return static_cast<uint64_t>(later) - static_cast<uint64_t>(earlier) >
           static_cast<uint64_t>(max_delta);
}

/** Validate a timestamp from the other party's clock against a local observation.
 * This permits bounded clock skew, not extra lifetime: callers must still check
 * the signed expiry and every local authorization/signing deadline separately.
 * Historical callers use their recorded observation or acceptance time. */
constexpr bool IsValidPaymasterPeerTimestamp(int64_t peer_time, int64_t observation_time)
{
    return peer_time > 0 && observation_time > 0 &&
           !TimeDeltaExceeds(peer_time, observation_time, MAX_PEER_CLOCK_SKEW_SECONDS);
}

/** Add seconds to a timestamp, clamping at the int64_t limits. */
constexpr int64_t SaturatingAddSeconds(int64_t timestamp, int64_t seconds)
{
    if (seconds > 0 && timestamp > std::numeric_limits<int64_t>::max() - seconds) {
        return std::numeric_limits<int64_t>::max();
    }
    if (seconds < 0 && timestamp < std::numeric_limits<int64_t>::min() - seconds) {
        return std::numeric_limits<int64_t>::min();
    }
    return timestamp + seconds;
}

/** Fresh payment authority expires at the deadline, not one second later.
 * Historical artifact verification and exact signed replay do not use this
 * predicate: their authenticity survives expiry. */
constexpr bool IsPaymasterAuthorizationCurrent(int64_t expires_at, int64_t now)
{
    return now > 0 && now < expires_at;
}

struct DDCents {
    int64_t value{0};
    SERIALIZE_METHODS(DDCents, obj) { READWRITE(obj.value); }
    friend bool operator==(const DDCents& a, const DDCents& b) { return a.value == b.value; }
    friend bool operator!=(const DDCents& a, const DDCents& b) { return !(a == b); }
};

struct DGBSatoshis {
    int64_t value{0};
    SERIALIZE_METHODS(DGBSatoshis, obj) { READWRITE(obj.value); }
    friend bool operator==(const DGBSatoshis& a, const DGBSatoshis& b) { return a.value == b.value; }
    friend bool operator!=(const DGBSatoshis& a, const DGBSatoshis& b) { return !(a == b); }
};

using PaymasterId = uint256;

struct PaymentBatchRecipient {
    CScript script_pub_key;
    DDCents amount;

    SERIALIZE_METHODS(PaymentBatchRecipient, obj) { READWRITE(obj.script_pub_key, obj.amount); }
    friend bool operator==(const PaymentBatchRecipient& a, const PaymentBatchRecipient& b)
    {
        return a.script_pub_key == b.script_pub_key && a.amount == b.amount;
    }
    friend bool operator!=(const PaymentBatchRecipient& a, const PaymentBatchRecipient& b) { return !(a == b); }
};

enum class FundingModel : uint8_t { USER_PAID, SPONSORED };
enum class SponsorshipScope : uint8_t { PUBLIC, RESTRICTED };
enum class FeeMode : uint8_t { DGB, PAYMASTER, AUTO };
enum class PrivacyProfile : uint8_t { STANDARD, HIGH };
enum class SelectionMode : uint8_t { LOWEST_TOTAL_COST, PRIVACY_WEIGHTED };

/** Additional signed and persisted terms for a provider-first fee replacement. */
inline constexpr uint16_t FEE_REPLACEMENT_VERSION_FLAG{0x0100};

/** Stable one-byte enum encoding with fail-closed range validation. */
template <uint8_t MaxValue>
struct EnumByteFormatter {
    template <typename Stream, typename Enum>
    void Ser(Stream& s, const Enum& value)
    {
        static_assert(std::is_enum_v<Enum>);
        const uint8_t encoded{static_cast<uint8_t>(value)};
        if (encoded > MaxValue) throw std::ios_base::failure("Invalid paymaster enum value");
        Serialize(s, encoded);
    }

    template <typename Stream, typename Enum>
    void Unser(Stream& s, Enum& value)
    {
        static_assert(std::is_enum_v<Enum>);
        uint8_t encoded;
        Unserialize(s, encoded);
        if (encoded > MaxValue) throw std::ios_base::failure("Invalid paymaster enum value");
        value = static_cast<Enum>(encoded);
    }
};

/** Return the rounded-up percentage fee, limited by a positive maximum;
 * maximum zero means uncapped. Return nullopt for invalid inputs or overflow.
 */
std::optional<DDCents> ComputePaymasterFee(
    DDCents payment, uint32_t fee_rate_bps,
    DDCents maximum_service_fee = DDCents{});

/** Compute the same rounded/capped fee for self-recovery. The fee is deducted
 * from the aggregate DD inputs, which may fund several ordinary-sized return
 * outputs. Require at least one minimum-sized return and a representable fee;
 * the transaction validator separately bounds every input/output and count. */
std::optional<DDCents> ComputePaymasterRecoveryFee(
    DDCents input_total, uint32_t fee_rate_bps,
    DDCents maximum_service_fee = DDCents{});

/** Return the exact carrier successor amount for a sub-1-DD fee. */
std::optional<DDCents> ComputeCarrierSuccessor(
    DDCents carrier, DDCents service_fee, std::string& error);

/** Invert the capped rounded Paymaster fee formula for a fixed total wallet
 * outflow. Returns the unique recipient payment whose service fee makes
 * payment + fee exactly equal gross_amount, or nullopt when no exact cent
 * split exists. A zero maximum means uncapped. */
std::optional<DDCents> ComputePaymasterPaymentFromGross(
    DDCents gross_amount,
    uint32_t fee_rate_bps,
    DDCents maximum_service_fee = DDCents{});

/** V1 request IDs are lowercase RFC 4122 textual UUIDs (8-4-4-4-12). */
bool IsCanonicalRequestId(std::string_view request_id);
bool IsValidPaymasterDisplayName(std::string_view display_name);

/** Direct transport supports numeric IPv4/IPv6 and Tor endpoints with an
 * explicit nonzero port. Local addresses require the caller's regtest opt-in;
 * other address networks cannot enter a payment connection or disclosure. */
bool IsSupportedPaymasterEndpoint(const CService& endpoint, bool allow_local_endpoint = false);

} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_TYPES_H
