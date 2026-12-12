// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file

 * Paymaster record codecs for maintenance, setup authorization, finance
 * history, backup and restore markers, carrier withdrawal plans, results,
 * reliability, equivocation evidence, provider blocks and outcome markers.

 * Split from paymasterdb.cpp without behavior change.
 */

#include <wallet/walletdb.h>
#include <wallet/paymasterdb_internal.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterfinancecache.h>
#include <wallet/wallet.h>
#include <paymaster/finance.h>

#include <chainparams.h>
#include <crypto/common.h>
#include <hash.h>
#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <ios>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace wallet {

namespace {
bool MaintenanceConflictClosuresReadable(WalletBatch& batch, const DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger)
{
    using namespace DigiDollar::Paymaster;
    for (const auto& record : ledger.records) {
        if (record.state != ProviderMaintenanceState::CONFLICT_SETTLED) continue;
        PaymasterConflictClosure closure;
        ProviderIdentityRecord identity;
        if (batch.ReadPaymasterConflictClosureWithStatus(record.transaction_id, closure) != DatabaseReadStatus::FOUND ||
            batch.ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND ||
            closure.provider_id != identity.provider_id || closure.authority_hash != GetPaymasterMaintenanceConflictAuthority(record)) return false;
    }
    return true;
}
} // namespace

bool WalletBatch::WritePaymasterMaintenanceLedger(
    const DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger,
    bool overwrite)
{
    using namespace DigiDollar::Paymaster;
    std::string error;
    if (!ValidateProviderMaintenanceLedger(ledger, error) || !MaintenanceConflictClosuresReadable(*this, ledger)) return false;
    const bool own = !PaymasterCheckpointInTransaction(this);
    if (own && !TxnBegin()) return false;
    const auto fail = [&] {
        PaymasterCheckpointFailed(this);
        if (own) TxnAbort();
        return false;
    };
    ProviderSetupAuthorization authorization;
    const auto setup_status = ReadPaymasterSetupAuthorizationWithStatus(authorization);
    if (setup_status != DatabaseReadStatus::FOUND && setup_status != DatabaseReadStatus::NOT_FOUND) return fail();
    const bool previously_revoked = authorization.revoked;
    ProviderMaintenanceLedger previous;
    const auto previous_status = m_batch->ReadWithStatus(DBKeys::PAYMASTER_MAINTENANCE_LEDGER, previous);
    if ((previous_status != DatabaseReadStatus::FOUND && previous_status != DatabaseReadStatus::NOT_FOUND) ||
        (previous_status == DatabaseReadStatus::FOUND && !ValidateProviderMaintenanceLedger(previous, error))) return fail();
    if (setup_status == DatabaseReadStatus::NOT_FOUND) {
        if (previous_status == DatabaseReadStatus::FOUND && previous.version != 1) return fail();
        // The permanent fence and V2 journal always commit together. Missing
        // V2 authority must never be mistaken for an unused generation.
        authorization.genesis_hash = Params().GenesisBlock().GetHash();
    }
    if (std::any_of(ledger.records.begin(), ledger.records.end(), [&](const auto& record) {
            return record.IsPreparation() && record.plan_id == authorization.plan_id &&
                   (record.state == ProviderMaintenanceState::RELEASED || record.state == ProviderMaintenanceState::CONFLICT_SETTLED);
        })) {
        authorization.revoked = true;
    }
    ProviderMaintenanceLedger current{ledger};
    current.version = ProviderMaintenanceLedger::CURRENT_VERSION;
    const bool write_authorization = setup_status == DatabaseReadStatus::NOT_FOUND || authorization.revoked != previously_revoked;
    if ((write_authorization && !WritePaymasterSetupAuthorization(authorization)) ||
        !WritePaymasterIC(DBKeys::PAYMASTER_MAINTENANCE_LEDGER, current, overwrite)) return fail();
    if (!own || TxnCommit()) return true;
    TxnAbort();
    return false;
}

DatabaseReadStatus WalletBatch::ReadPaymasterMaintenanceLedgerWithStatus(
    DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger)
{
    using namespace DigiDollar::Paymaster;
    std::string error;
    ledger = {};
    const auto status = m_batch->ReadWithStatus(DBKeys::PAYMASTER_MAINTENANCE_LEDGER, ledger);
    if ((status == DatabaseReadStatus::FOUND || status == DatabaseReadStatus::READ_ERROR) &&
        ledger.version != 1 && ledger.version != ProviderMaintenanceLedger::CURRENT_VERSION) {
        return DatabaseReadStatus::UNSUPPORTED_VERSION;
    }
    if (status != DatabaseReadStatus::FOUND) return status;
    ProviderSetupAuthorization authorization;
    const auto setup_status = ReadPaymasterSetupAuthorizationWithStatus(authorization);
    if (setup_status != DatabaseReadStatus::FOUND &&
        (setup_status != DatabaseReadStatus::NOT_FOUND || ledger.version != 1)) {
        return setup_status == DatabaseReadStatus::NOT_FOUND ? DatabaseReadStatus::READ_ERROR : setup_status;
    }
    return ValidateProviderMaintenanceLedger(ledger, error) && MaintenanceConflictClosuresReadable(*this, ledger)
        ? DatabaseReadStatus::FOUND : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::WritePaymasterSetupAuthorization(
    const DigiDollar::Paymaster::ProviderSetupAuthorization& authorization)
{
    using namespace DigiDollar::Paymaster;
    std::string error;
    if (!ValidateProviderSetupAuthorization(authorization, error) ||
        authorization.genesis_hash != Params().GenesisBlock().GetHash()) return false;
    ProviderIdentityRecord identity;
    if (authorization.generation != 0 &&
        (ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND ||
         identity.provider_id != authorization.provider_id)) return false;
    ProviderSetupAuthorization previous;
    const auto status = ReadPaymasterSetupAuthorizationWithStatus(previous);
    if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) return false;
    if (status == DatabaseReadStatus::NOT_FOUND && authorization.generation > 1) return false;
    if (status == DatabaseReadStatus::FOUND &&
        (authorization.generation < previous.generation ||
         authorization.generation - previous.generation > 1 ||
         (previous.generation != 0 && authorization.provider_id != previous.provider_id) ||
         (authorization.generation == previous.generation &&
          (authorization.provider_id != previous.provider_id || authorization.plan_id != previous.plan_id ||
           (previous.revoked && !authorization.revoked))))) return false;
    return WritePaymasterIC(DBKeys::PAYMASTER_SETUP_AUTHORIZATION, authorization);
}

DatabaseReadStatus WalletBatch::ReadPaymasterSetupAuthorizationWithStatus(
    DigiDollar::Paymaster::ProviderSetupAuthorization& authorization)
{
    std::string error;
    const auto status = ReadPaymasterVersionedRecord(DBKeys::PAYMASTER_SETUP_AUTHORIZATION, authorization);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (!DigiDollar::Paymaster::ValidateProviderSetupAuthorization(authorization, error) ||
        authorization.genesis_hash != Params().GenesisBlock().GetHash()) return DatabaseReadStatus::READ_ERROR;
    DigiDollar::Paymaster::ProviderIdentityRecord identity;
    if (authorization.generation != 0 &&
        (ReadPaymasterIdentityWithStatus(identity) != DatabaseReadStatus::FOUND ||
         identity.provider_id != authorization.provider_id)) return DatabaseReadStatus::READ_ERROR;
    return DatabaseReadStatus::FOUND;
}

bool WalletBatch::ReadPaymasterMaintenanceLedger(
    DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger)
{
    return ReadPaymasterMaintenanceLedgerWithStatus(ledger) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::HasPaymasterMaintenanceLedger()
{
    return m_batch->Exists(DBKeys::PAYMASTER_MAINTENANCE_LEDGER);
}

namespace {
using namespace DigiDollar::Paymaster;
const std::string FINANCE_EVENT{"pmfinevent"};
const std::string FINANCE_TIME{"pmfintime"};
const std::string FINANCE_TX{"pmfintx"};
const std::string FINANCE_DAY{"pmfinday"};
using FinanceOrder = std::array<unsigned char, 40>;
using FinanceDay = std::array<unsigned char, 8>;

template <typename T> struct StrictFinanceRecord : T {
    template <typename Stream> void Unserialize(Stream& stream)
    {
        stream >> static_cast<T&>(*this);
        if (!stream.empty()) throw std::ios_base::failure("finance record trailing bytes");
    }
};

struct FinanceVersion {
    uint16_t version{0};
    SERIALIZE_METHODS(FinanceVersion, obj) { READWRITE(obj.version); }
};

int64_t FinanceEventTime(const ProviderFinanceEvent& event)
{
    return event.state == ProviderFinanceEventState::CONFIRMED ? event.confirmed_at : event.created_at;
}

FinanceOrder FinanceTimeKey(const ProviderFinanceEvent& event)
{
    FinanceOrder key;
    WriteBE64(key.data(), ~uint64_t(FinanceEventTime(event)));
    // uint256 ordering compares its stored bytes. Complement them for the
    // same descending tie-break without relying on little-endian integers.
    for (size_t i = 0; i < 32; ++i) key[8 + i] = ~event.event_id.begin()[i];
    return key;
}

FinanceDay FinanceDayKey(int64_t day)
{
    FinanceDay key;
    WriteBE64(key.data(), uint64_t(day));
    return key;
}

DataStream FinancePrefix(const std::string& type)
{
    DataStream prefix;
    prefix << type;
    return prefix;
}

bool ValidFinanceTotals(const ProviderFinanceTotals& totals)
{
    ProviderFinanceTotals checked;
    std::string error;
    if (totals.total.version != ProviderFinanceDailyTotals::CURRENT_VERSION ||
        totals.total.day_start < 0 || !AddProviderFinanceTotals(checked, totals, error)) return false;
    const uint64_t transfers = uint64_t(totals.total.user_paid_transfers) +
        totals.total.public_sponsored_transfers + totals.total.restricted_sponsored_transfers;
    if (transfers != totals.total.successful_transfers) return false;
    int64_t income{0}, cost{0};
    for (size_t i = 0; i < totals.income.size(); ++i) {
        if (totals.income[i] > totals.total.dd_income.value - income ||
            totals.cost[i] > totals.total.dgb_cost.value - cost) return false;
        income += totals.income[i];
        cost += totals.cost[i];
    }
    return true;
}

bool EmptyFinanceTotals(const ProviderFinanceTotals& totals)
{
    auto copy = totals;
    copy.total.day_start = 0;
    return copy == ProviderFinanceTotals{};
}

struct FinanceCursor {
    uint16_t version{1};
    uint256 genesis;
    PaymasterId provider;
    uint8_t period{0};
    int64_t cutoff{0};
    uint64_t revision{0};
    FinanceOrder position{};
    SERIALIZE_METHODS(FinanceCursor, obj)
    {
        READWRITE(obj.version, obj.genesis, obj.provider, obj.period,
                  obj.cutoff, obj.revision, obj.position);
    }
};
} // namespace

DatabaseReadStatus WalletBatch::ReadPaymasterFinanceMetadata(ProviderFinanceMetadata& metadata)
{
    metadata = {};
    FinanceVersion version;
    auto status = m_batch->ReadWithStatus(DBKeys::PAYMASTER_FINANCE_LEDGER, version);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (version.version != ProviderFinanceMetadata::CURRENT_VERSION) return DatabaseReadStatus::UNSUPPORTED_VERSION;
    StrictFinanceRecord<ProviderFinanceMetadata> record;
    status = m_batch->ReadWithStatus(DBKeys::PAYMASTER_FINANCE_LEDGER, record);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (record.genesis_hash.IsNull() || record.provider_id.IsNull() ||
        record.history_complete_from <= 0 || record.updated_at < record.history_complete_from ||
        record.revision == 0 || record.event_count > MAX_PROVIDER_FINANCE_EVENTS ||
        record.totals.total.day_start != 0 || !ValidFinanceTotals(record.totals) ||
        uint64_t(record.totals.total.successful_transfers) + record.totals.total.maintenance_transactions > record.event_count) {
        return DatabaseReadStatus::READ_ERROR;
    }
    metadata = record;
    return DatabaseReadStatus::FOUND;
}

DatabaseReadStatus WalletBatch::ReadPaymasterFinanceEvent(const uint256& event_id,
                                                         ProviderFinanceEvent& event)
{
    event = {};
    StrictFinanceRecord<ProviderFinanceEvent> record;
    auto status = m_batch->ReadWithStatus(std::make_pair(FINANCE_EVENT, event_id), record);
    if (status != DatabaseReadStatus::FOUND) return status;
    std::string error;
    if (record.event_id != event_id || !ValidateProviderFinanceEvent(record, error)) return DatabaseReadStatus::READ_ERROR;
    event = record;
    return DatabaseReadStatus::FOUND;
}

bool WalletBatch::MigratePaymasterFinanceLedger(std::string& error)
{
    error.clear();
    FinanceVersion version;
    const auto status = m_batch->ReadWithStatus(DBKeys::PAYMASTER_FINANCE_LEDGER, version);
    if (status == DatabaseReadStatus::NOT_FOUND) return true;
    if (status != DatabaseReadStatus::FOUND) {
        error = "PAYMASTER_INVALID_FINANCE_LEDGER";
        return false;
    }
    if (version.version == ProviderFinanceMetadata::CURRENT_VERSION) {
        ProviderFinanceMetadata metadata;
        if (ReadPaymasterFinanceMetadata(metadata) == DatabaseReadStatus::FOUND) return true;
        error = "PAYMASTER_INVALID_FINANCE_LEDGER";
        return false;
    }
    if (version.version != ProviderFinanceLedger::CURRENT_VERSION) {
        error = "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION";
        return false;
    }
    StrictFinanceRecord<ProviderFinanceLedger> legacy;
    if (m_batch->ReadWithStatus(DBKeys::PAYMASTER_FINANCE_LEDGER, legacy) != DatabaseReadStatus::FOUND ||
        !ValidateProviderFinanceLedger(legacy, error)) {
        if (error.empty()) error = "PAYMASTER_INVALID_FINANCE_LEDGER";
        return false;
    }
    if (!WritePaymasterFinanceLedger(legacy)) {
        error = "PAYMASTER_FINANCE_MIGRATION_FAILED";
        return false;
    }
    return true;
}

bool WalletBatch::WritePaymasterFinanceEvents(const ProviderFinanceMetadata& initial,
                                             const std::vector<ProviderFinanceEvent>& events,
                                             std::string& error, bool queue_reconciliation)
{
    return WritePaymasterFinanceEventsInternal(initial, events, nullptr, error, queue_reconciliation);
}

bool WalletBatch::ReplacePaymasterFinanceTransfer(const ProviderFinanceMetadata& initial,
    const ProviderFinanceEvent& previous, const ProviderFinanceEvent& confirmed, std::string& error)
{
    if (!PaymasterCheckpointInTransaction(this) || previous.kind != ProviderFinanceEventKind::TRANSFER ||
        previous.transaction_id == confirmed.transaction_id || confirmed.state != ProviderFinanceEventState::CONFIRMED) {
        error = "PAYMASTER_FINANCE_REPLACEMENT_BINDING";
        return false;
    }
    return WritePaymasterFinanceEventsInternal(initial, {confirmed}, &previous, error, true);
}

bool WalletBatch::WritePaymasterFinanceEventsInternal(const ProviderFinanceMetadata& initial,
    const std::vector<ProviderFinanceEvent>& events, const ProviderFinanceEvent* previous_transfer,
    std::string& error, bool queue_reconciliation)
{
    if (!MigratePaymasterFinanceLedger(error)) return false;
    ProviderFinanceMetadata metadata;
    const auto status = ReadPaymasterFinanceMetadata(metadata);
    if (status != DatabaseReadStatus::FOUND && status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_INVALID_FINANCE_LEDGER";
        return false;
    }
    const bool create = status == DatabaseReadStatus::NOT_FOUND;
    if (create) {
        metadata = initial;
        metadata.version = ProviderFinanceMetadata::CURRENT_VERSION;
        metadata.revision = 0;
        metadata.event_count = 0;
        metadata.totals = {};
    }
    if (metadata.genesis_hash.IsNull() || metadata.provider_id.IsNull() ||
        metadata.genesis_hash != initial.genesis_hash || metadata.provider_id != initial.provider_id ||
        metadata.history_complete_from <= 0 || metadata.updated_at < metadata.history_complete_from ||
        metadata.revision == std::numeric_limits<uint64_t>::max()) {
        error = "PAYMASTER_FINANCE_LEDGER_BINDING_MISMATCH";
        return false;
    }
    const bool own = !PaymasterCheckpointInTransaction(this);
    if (own && !TxnBegin()) { error = "PAYMASTER_DATABASE_BEGIN"; return false; }
    const auto fail = [&](const char* fallback) {
        if (error.empty()) error = fallback;
        PaymasterCheckpointFailed(this);
        if (own) TxnAbort();
        return false;
    };
    bool changed = create || (initial.earlier_history_partial && !metadata.earlier_history_partial);
    metadata.earlier_history_partial |= initial.earlier_history_partial;
    if (changed) metadata.updated_at = std::max(metadata.updated_at, initial.updated_at);
    for (const auto& event : events) {
        if (!ValidateProviderFinanceEvent(event, error) || event.genesis_hash != metadata.genesis_hash ||
            event.provider_id != metadata.provider_id) return fail("PAYMASTER_FINANCE_LEDGER_BINDING_MISMATCH");
        ProviderFinanceEvent old;
        const auto old_status = ReadPaymasterFinanceEvent(event.event_id, old);
        if (old_status != DatabaseReadStatus::FOUND && old_status != DatabaseReadStatus::NOT_FOUND) {
            return fail("PAYMASTER_INVALID_FINANCE_EVENT");
        }
        const bool exists = old_status == DatabaseReadStatus::FOUND;
        if (previous_transfer) {
            ProviderFinanceEvent binding = event;
            binding.transaction_id = previous_transfer->transaction_id;
            binding.dgb_cost = previous_transfer->dgb_cost;
            if (!exists || old.updated_at != previous_transfer->updated_at ||
                old.confirmed_at != previous_transfer->confirmed_at || old.state != previous_transfer->state ||
                event.updated_at <= old.updated_at || !CheckProviderFinanceEventBinding(old, *previous_transfer, error) ||
                !CheckProviderFinanceEventBinding(old, binding, error)) {
                return fail("PAYMASTER_FINANCE_REPLACEMENT_BINDING");
            }
        } else if (exists) {
            if (!CheckProviderFinanceEventBinding(old, event, error)) return fail("PAYMASTER_FINANCE_EVENT_CONFLICT");
            if (event.updated_at < old.updated_at) continue;
            if (event.updated_at == old.updated_at) {
                if (event.state != old.state || event.confirmed_at != old.confirmed_at) {
                    return fail("PAYMASTER_FINANCE_EVENT_STATE_CONFLICT");
                }
                continue;
            }
        } else if (metadata.event_count >= MAX_PROVIDER_FINANCE_EVENTS) {
            return fail("PAYMASTER_FINANCE_LEDGER_FULL");
        }
        const auto contribute = [&](const ProviderFinanceEvent& contribution, int sign) {
            if (!ApplyProviderFinanceContribution(metadata.totals, contribution, sign, error)) return false;
            if (contribution.state != ProviderFinanceEventState::CONFIRMED) return true;
            const int64_t day = (contribution.confirmed_at / PROVIDER_BUDGET_WINDOW_SECONDS) * PROVIDER_BUDGET_WINDOW_SECONDS;
            const auto key = std::make_pair(FINANCE_DAY, FinanceDayKey(day));
            StrictFinanceRecord<ProviderFinanceTotals> daily;
            const auto read = m_batch->ReadWithStatus(key, daily);
            if (read != DatabaseReadStatus::FOUND && read != DatabaseReadStatus::NOT_FOUND) return false;
            if (read == DatabaseReadStatus::FOUND &&
                (daily.total.day_start != day || !ValidFinanceTotals(daily))) return false;
            daily.total.day_start = day;
            if (!ApplyProviderFinanceContribution(daily, contribution, sign, error)) return false;
            if (EmptyFinanceTotals(daily)) return ErasePaymasterIC(key);
            return WritePaymasterIC(key, static_cast<const ProviderFinanceTotals&>(daily));
        };
        if ((exists && !contribute(old, -1)) || !contribute(event, 1)) {
            return fail("PAYMASTER_INVALID_FINANCE_TOTALS");
        }
        if (exists && !ErasePaymasterIC(std::make_pair(FINANCE_TIME, FinanceTimeKey(old)))) {
            return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
        }
        if (previous_transfer &&
            !ErasePaymasterIC(std::make_pair(FINANCE_TX, std::make_pair(old.transaction_id, old.event_id)))) {
            return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
        }
        if (!WritePaymasterIC(std::make_pair(FINANCE_EVENT, event.event_id), event) ||
            !WritePaymasterIC(std::make_pair(FINANCE_TIME, FinanceTimeKey(event)), event.event_id) ||
            !WritePaymasterIC(std::make_pair(FINANCE_TX, std::make_pair(event.transaction_id, event.event_id)), event.event_id)) {
            return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
        }
        if (!exists) ++metadata.event_count;
        metadata.updated_at = std::max(metadata.updated_at, event.updated_at);
        QueuePaymasterFinanceEvent(this, m_database, event, exists ? &old : nullptr, queue_reconciliation);
        changed = true;
    }
    if (changed) {
        ++metadata.revision;
        if (!WritePaymasterIC(DBKeys::PAYMASTER_FINANCE_LEDGER, metadata)) return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
    }
    if (own && !TxnCommit()) return fail("PAYMASTER_DATABASE_COMMIT");
    return true;
}

bool WalletBatch::WritePaymasterFinanceLedger(
    const DigiDollar::Paymaster::ProviderFinanceLedger& ledger,
    bool overwrite)
{
    std::string error;
    if (!ValidateProviderFinanceLedger(ledger, error) ||
        (!overwrite && HasPaymasterFinanceLedger())) return false;
    ProviderFinanceMetadata metadata;
    FinanceVersion version;
    const auto previous = m_batch->ReadWithStatus(DBKeys::PAYMASTER_FINANCE_LEDGER, version);
    if (previous != DatabaseReadStatus::FOUND && previous != DatabaseReadStatus::NOT_FOUND) return false;
    if (previous == DatabaseReadStatus::FOUND) {
        if (version.version == ProviderFinanceMetadata::CURRENT_VERSION) {
            if (ReadPaymasterFinanceMetadata(metadata) != DatabaseReadStatus::FOUND ||
                metadata.genesis_hash != ledger.genesis_hash || metadata.provider_id != ledger.provider_id ||
                metadata.revision == std::numeric_limits<uint64_t>::max()) return false;
        } else if (version.version != ProviderFinanceLedger::CURRENT_VERSION) {
            return false;
        }
    }
    metadata.genesis_hash = ledger.genesis_hash;
    metadata.provider_id = ledger.provider_id;
    metadata.history_complete_from = ledger.history_complete_from;
    metadata.earlier_history_partial = ledger.earlier_history_partial;
    metadata.updated_at = ledger.updated_at;
    metadata.event_count = ledger.events.size();
    metadata.totals = {};
    ++metadata.revision;
    std::map<int64_t, ProviderFinanceTotals> days;
    for (const auto& event : ledger.events) {
        if (!ApplyProviderFinanceContribution(metadata.totals, event, 1, error)) return false;
        if (event.state == ProviderFinanceEventState::CONFIRMED) {
            const int64_t day = (event.confirmed_at / PROVIDER_BUDGET_WINDOW_SECONDS) * PROVIDER_BUDGET_WINDOW_SECONDS;
            auto& totals = days[day];
            totals.total.day_start = day;
            if (!ApplyProviderFinanceContribution(totals, event, 1, error)) return false;
        }
    }
    const bool own = !PaymasterCheckpointInTransaction(this);
    if (own && !TxnBegin()) return false;
    const auto fail = [&] {
        PaymasterCheckpointFailed(this);
        if (own) TxnAbort();
        return false;
    };
    // Snapshot replacement is reserved for migration/rebuild and legacy
    // internal callers. Normal event updates use WritePaymasterFinanceEvents.
    if (!PaymasterCheckpointWrite(this, *m_batch, m_database)) return fail();
    for (const auto& prefix : {FINANCE_EVENT, FINANCE_TIME, FINANCE_TX, FINANCE_DAY}) {
        if (!ErasePaymasterCheckpointPrefix(this, *m_batch, FinancePrefix(prefix))) return fail();
    }
    for (const auto& event : ledger.events) {
        if (!WritePaymasterIC(std::make_pair(FINANCE_EVENT, event.event_id), event) ||
            !WritePaymasterIC(std::make_pair(FINANCE_TIME, FinanceTimeKey(event)), event.event_id) ||
            !WritePaymasterIC(std::make_pair(FINANCE_TX, std::make_pair(event.transaction_id, event.event_id)), event.event_id)) return fail();
    }
    for (const auto& [day, totals] : days) {
        if (!WritePaymasterIC(std::make_pair(FINANCE_DAY, FinanceDayKey(day)), totals)) return fail();
    }
    if (!WritePaymasterIC(DBKeys::PAYMASTER_FINANCE_LEDGER, metadata)) return fail();
    QueuePaymasterFinanceRebuild(this, m_database);
    if (own && !TxnCommit()) return fail();
    return true;
}

bool WalletBatch::RepairPaymasterFinanceDerivations(
    const uint256& genesis, const uint256& provider, ProviderFinanceLedger& ledger, std::string& error)
{
    error.clear();
    ledger = {};
    const auto invalid = [&](const char* code) { ledger = {}; error = code; return false; };
    FinanceVersion version;
    const auto header = m_batch->ReadWithStatus(DBKeys::PAYMASTER_FINANCE_LEDGER, version);
    if (header == DatabaseReadStatus::NOT_FOUND) return true;
    if (header != DatabaseReadStatus::FOUND) return invalid("PAYMASTER_INVALID_FINANCE_LEDGER");
    if (version.version == ProviderFinanceLedger::CURRENT_VERSION) {
        if (!MigratePaymasterFinanceLedger(error)) return false;
    } else if (version.version != ProviderFinanceMetadata::CURRENT_VERSION) {
        return invalid("PAYMASTER_UNSUPPORTED_PERSISTED_VERSION");
    }
    // Identity, provenance, version and source completeness remain mandatory.
    // The totals are derived and deliberately not trusted as read prerequisites.
    StrictFinanceRecord<ProviderFinanceMetadata> metadata;
    if (m_batch->ReadWithStatus(DBKeys::PAYMASTER_FINANCE_LEDGER, metadata) != DatabaseReadStatus::FOUND ||
        metadata.version != ProviderFinanceMetadata::CURRENT_VERSION ||
        metadata.genesis_hash != genesis || metadata.provider_id != provider || genesis.IsNull() || provider.IsNull() ||
        metadata.history_complete_from <= 0 || metadata.updated_at < metadata.history_complete_from ||
        metadata.revision == 0 || metadata.event_count > MAX_PROVIDER_FINANCE_EVENTS ||
        metadata.totals.total.version != ProviderFinanceDailyTotals::CURRENT_VERSION) {
        return invalid("PAYMASTER_INVALID_FINANCE_LEDGER");
    }
    ledger.genesis_hash = genesis;
    ledger.provider_id = provider;
    ledger.history_complete_from = metadata.history_complete_from;
    ledger.earlier_history_partial = metadata.earlier_history_partial;
    ledger.updated_at = metadata.updated_at;
    ProviderFinanceTotals totals;
    std::map<int64_t, ProviderFinanceTotals> days;
    auto cursor = m_batch->GetNewPrefixCursor(FinancePrefix(FINANCE_EVENT));
    if (!cursor) return invalid("PAYMASTER_FINANCE_READ_FAILED");
    while (true) {
        DataStream key, value;
        const auto next = cursor->Next(key, value);
        if (next == DatabaseCursor::Status::DONE) break;
        if (next != DatabaseCursor::Status::MORE || ledger.events.size() >= metadata.event_count) {
            return invalid("PAYMASTER_INVALID_FINANCE_EVENT");
        }
        try {
            std::string type;
            uint256 id;
            ProviderFinanceEvent event;
            key >> type >> id;
            value >> event;
            if (!key.empty() || !value.empty() || type != FINANCE_EVENT || event.event_id != id ||
                event.genesis_hash != genesis || event.provider_id != provider || event.updated_at > metadata.updated_at ||
                !ApplyProviderFinanceContribution(totals, event, 1, error)) {
                return invalid("PAYMASTER_INVALID_FINANCE_EVENT");
            }
            if (event.state == ProviderFinanceEventState::CONFIRMED) {
                const int64_t day = (event.confirmed_at / PROVIDER_BUDGET_WINDOW_SECONDS) * PROVIDER_BUDGET_WINDOW_SECONDS;
                auto& daily = days[day];
                daily.total.day_start = day;
                if (!ApplyProviderFinanceContribution(daily, event, 1, error)) return invalid("PAYMASTER_INVALID_FINANCE_EVENT");
            }
            ledger.events.push_back(std::move(event));
        } catch (const std::exception&) { return invalid("PAYMASTER_INVALID_FINANCE_EVENT"); }
    }
    cursor.reset();
    if (ledger.events.size() != metadata.event_count) return invalid("PAYMASTER_INVALID_FINANCE_EVENT");
    for (const auto& [day, daily] : days) ledger.daily_totals.push_back(daily.total);

    using EncodedRecords = std::map<SerializeData, SerializeData>;
    EncodedRecords expected;
    const auto add = [&](const auto& key, const auto& value) {
        DataStream encoded_key, encoded_value;
        encoded_key << key;
        encoded_value << value;
        expected.emplace(SerializeData{encoded_key.begin(), encoded_key.end()},
                         SerializeData{encoded_value.begin(), encoded_value.end()});
    };
    for (const auto& event : ledger.events) {
        add(std::make_pair(FINANCE_TIME, FinanceTimeKey(event)), event.event_id);
        add(std::make_pair(FINANCE_TX, std::make_pair(event.transaction_id, event.event_id)), event.event_id);
    }
    for (const auto& [day, daily] : days) add(std::make_pair(FINANCE_DAY, FinanceDayKey(day)), daily);
    bool repair = !(metadata.totals == totals);
    auto& remaining = expected;
    for (const auto& prefix : {FINANCE_TIME, FINANCE_TX, FINANCE_DAY}) {
        cursor = m_batch->GetNewPrefixCursor(FinancePrefix(prefix));
        if (!cursor) return invalid("PAYMASTER_FINANCE_READ_FAILED");
        while (true) {
            DataStream key, value;
            const auto next = cursor->Next(key, value);
            if (next == DatabaseCursor::Status::DONE) break;
            if (next != DatabaseCursor::Status::MORE) return invalid("PAYMASTER_FINANCE_READ_FAILED");
            if (prefix == FINANCE_DAY && value.size() >= sizeof(uint16_t)) {
                DataStream encoded;
                encoded.write(value);
                FinanceVersion daily;
                encoded >> daily;
                if (daily.version != ProviderFinanceDailyTotals::CURRENT_VERSION) {
                    return invalid("PAYMASTER_UNSUPPORTED_PERSISTED_VERSION");
                }
            }
            const auto found = remaining.find(SerializeData{key.begin(), key.end()});
            if (found == remaining.end() || found->second != SerializeData{value.begin(), value.end()}) repair = true;
            if (found != remaining.end()) remaining.erase(found);
        }
        cursor.reset();
    }
    repair |= !remaining.empty();
    if (!repair) return true;
    if (metadata.revision == std::numeric_limits<uint64_t>::max()) return invalid("PAYMASTER_FINANCE_REVISION_EXHAUSTED");
    metadata.totals = totals;
    ++metadata.revision;
    const bool own = !PaymasterCheckpointInTransaction(this);
    if (own && !TxnBegin()) return invalid("PAYMASTER_DATABASE_BEGIN");
    const auto fail = [&](const char* code) {
        PaymasterCheckpointFailed(this);
        if (own) TxnAbort();
        return invalid(code);
    };
    if (!PaymasterCheckpointWrite(this, *m_batch, m_database)) return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
    for (const auto& prefix : {FINANCE_TIME, FINANCE_TX, FINANCE_DAY}) {
        if (!ErasePaymasterCheckpointPrefix(this, *m_batch, FinancePrefix(prefix))) return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
    }
    // Preserve every immutable event byte. Only disposable derivations change.
    for (const auto& event : ledger.events) {
        if (!WritePaymasterIC(std::make_pair(FINANCE_TIME, FinanceTimeKey(event)), event.event_id) ||
            !WritePaymasterIC(std::make_pair(FINANCE_TX, std::make_pair(event.transaction_id, event.event_id)), event.event_id)) {
            return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
        }
    }
    for (const auto& [day, daily] : days) {
        if (!WritePaymasterIC(std::make_pair(FINANCE_DAY, FinanceDayKey(day)), daily)) return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
    }
    if (!WritePaymasterIC(DBKeys::PAYMASTER_FINANCE_LEDGER, static_cast<const ProviderFinanceMetadata&>(metadata))) {
        return fail("PAYMASTER_FINANCE_DATABASE_WRITE");
    }
    QueuePaymasterFinanceRebuild(this, m_database);
    if (own && !TxnCommit()) return fail("PAYMASTER_DATABASE_COMMIT");
    return true;
}

DatabaseReadStatus WalletBatch::ReadPaymasterFinanceLedgerWithStatus(
    DigiDollar::Paymaster::ProviderFinanceLedger& ledger)
{
    std::string error;
    ledger = {};
    if (!MigratePaymasterFinanceLedger(error)) {
        return error == "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" ?
            DatabaseReadStatus::UNSUPPORTED_VERSION : DatabaseReadStatus::READ_ERROR;
    }
    ProviderFinanceMetadata metadata;
    const auto status = ReadPaymasterFinanceMetadata(metadata);
    if (status != DatabaseReadStatus::FOUND) return status;
    ledger.genesis_hash = metadata.genesis_hash;
    ledger.provider_id = metadata.provider_id;
    ledger.history_complete_from = metadata.history_complete_from;
    ledger.earlier_history_partial = metadata.earlier_history_partial;
    ledger.updated_at = metadata.updated_at;
    auto cursor = m_batch->GetNewPrefixCursor(FinancePrefix(FINANCE_EVENT));
    if (!cursor) return DatabaseReadStatus::READ_ERROR;
    ProviderFinanceTotals all;
    std::map<int64_t, ProviderFinanceTotals> days;
    while (true) {
        DataStream key, value;
        const auto next = cursor->Next(key, value);
        if (next == DatabaseCursor::Status::DONE) break;
        if (next != DatabaseCursor::Status::MORE || ledger.events.size() >= metadata.event_count) return DatabaseReadStatus::READ_ERROR;
        try {
            std::string type;
            uint256 id;
            ProviderFinanceEvent event;
            key >> type >> id;
            value >> event;
            if (!key.empty() || !value.empty() || type != FINANCE_EVENT || event.event_id != id ||
                event.genesis_hash != metadata.genesis_hash || event.provider_id != metadata.provider_id ||
                !ApplyProviderFinanceContribution(all, event, 1, error)) return DatabaseReadStatus::READ_ERROR;
            if (event.state == ProviderFinanceEventState::CONFIRMED) {
                const int64_t day = (event.confirmed_at / PROVIDER_BUDGET_WINDOW_SECONDS) * PROVIDER_BUDGET_WINDOW_SECONDS;
                auto& totals = days[day];
                totals.total.day_start = day;
                if (!ApplyProviderFinanceContribution(totals, event, 1, error)) return DatabaseReadStatus::READ_ERROR;
            }
            ledger.events.push_back(std::move(event));
        } catch (const std::exception&) { return DatabaseReadStatus::READ_ERROR; }
    }
    if (ledger.events.size() != metadata.event_count || !(all == metadata.totals)) return DatabaseReadStatus::READ_ERROR;
    cursor = m_batch->GetNewPrefixCursor(FinancePrefix(FINANCE_DAY));
    if (!cursor) return DatabaseReadStatus::READ_ERROR;
    while (true) {
        DataStream key, value;
        const auto next = cursor->Next(key, value);
        if (next == DatabaseCursor::Status::DONE) break;
        if (next != DatabaseCursor::Status::MORE) return DatabaseReadStatus::READ_ERROR;
        try {
            std::string type;
            FinanceDay day_key;
            ProviderFinanceTotals totals;
            key >> type >> day_key;
            value >> totals;
            const auto expected = days.find(totals.total.day_start);
            if (!key.empty() || !value.empty() || type != FINANCE_DAY ||
                day_key != FinanceDayKey(totals.total.day_start) || expected == days.end() ||
                !(totals == expected->second)) return DatabaseReadStatus::READ_ERROR;
            ledger.daily_totals.push_back(totals.total);
            days.erase(expected);
        } catch (const std::exception&) { return DatabaseReadStatus::READ_ERROR; }
    }
    if (!days.empty()) return DatabaseReadStatus::READ_ERROR;
    return ValidateProviderFinanceLedger(ledger, error) ? DatabaseReadStatus::FOUND : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterFinanceTransactionEvents(const uint256& txid,
                                                        std::vector<ProviderFinanceEvent>& events,
                                                        size_t limit, const uint256& after, bool* has_more)
{
    events.clear();
    if (has_more) *has_more = false;
    if (txid.IsNull() || limit == 0 || limit > MAX_PROVIDER_FINANCE_EVENTS) return false;
    DataStream prefix;
    prefix << FINANCE_TX << txid;
    SerializeData end{prefix.begin(), prefix.end()};
    while (!end.empty() && end.back() == std::byte{0xff}) end.pop_back();
    if (!end.empty()) end.back() = std::byte{static_cast<unsigned char>(std::to_integer<unsigned char>(end.back()) + 1)};
    DataStream start;
    start << FINANCE_TX << txid;
    if (!after.IsNull()) start << after;
    auto cursor = m_batch->GetNewRangeCursor(start, end);
    if (!cursor) return false;
    while (true) {
        DataStream key, value;
        const auto next = cursor->Next(key, value);
        if (next == DatabaseCursor::Status::DONE) return true;
        if (next != DatabaseCursor::Status::MORE) return false;
        try {
            std::string type;
            uint256 transaction, id;
            uint256 indexed_id;
            key >> type >> transaction >> id;
            value >> indexed_id;
            if (!key.empty() || !value.empty() || indexed_id != id || type != FINANCE_TX || transaction != txid) return false;
            if (!after.IsNull() && !(after < id)) continue;
            if (events.size() == limit) {
                if (!has_more) return false;
                *has_more = true;
                return true;
            }
            ProviderFinanceEvent event;
            if (ReadPaymasterFinanceEvent(id, event) != DatabaseReadStatus::FOUND || event.transaction_id != txid) return false;
            events.push_back(std::move(event));
        } catch (const std::exception&) { return false; }
    }
}

bool WalletBatch::ReadPaymasterFinanceReport(const ProviderFinanceQuery& query,
                                            ProviderFinanceReport& report, std::string& error)
{
    std::optional<std::pair<int64_t, uint256>> position;
    return ReadPaymasterFinanceReport(query, report, error, position);
}

bool WalletBatch::ReadPaymasterFinanceReport(const ProviderFinanceQuery& query,
                                            ProviderFinanceReport& report, std::string& error,
                                            std::optional<std::pair<int64_t, uint256>>& cursor_position)
{
    report = {};
    cursor_position.reset();
    error.clear();
    auto fail = [&](const char* reason) { report = {}; error = reason; return false; };
    if (query.now <= 0 || query.now > std::numeric_limits<int64_t>::max() - PROVIDER_BUDGET_WINDOW_SECONDS || query.limit == 0 || query.limit > 10000 ||
        uint8_t(query.period) > uint8_t(ProviderFinancePeriod::ALL) ||
        (!query.include_events && !query.cursor.empty())) return fail("PAYMASTER_INVALID_FINANCE_QUERY");
    if (!MigratePaymasterFinanceLedger(error)) return false;
    if (ReadPaymasterFinanceMetadata(report.metadata) != DatabaseReadStatus::FOUND) return fail("PAYMASTER_FINANCE_READ_FAILED");
    const int64_t today = (query.now / PROVIDER_BUDGET_WINDOW_SECONDS) * PROVIDER_BUDGET_WINDOW_SECONDS;
    const std::array<int64_t, 4> cutoffs{today, std::max<int64_t>(0, today - 6 * PROVIDER_BUDGET_WINDOW_SECONDS),
                                      std::max<int64_t>(0, today - 29 * PROVIDER_BUDGET_WINDOW_SECONDS), 0};
    const int64_t cutoff = cutoffs[size_t(query.period)];
    report.periods[size_t(ProviderFinancePeriod::ALL)] = report.metadata.totals;
    // At most 366 calendar buckets are needed for all summaries and the chart.
    DataStream start = FinancePrefix(FINANCE_DAY);
    start << FinanceDayKey(std::max<int64_t>(0, today - 365 * PROVIDER_BUDGET_WINDOW_SECONDS));
    DataStream end = FinancePrefix(FINANCE_DAY);
    end << FinanceDayKey(today + PROVIDER_BUDGET_WINDOW_SECONDS);
    auto cursor = m_batch->GetNewRangeCursor(start, end);
    if (!cursor) return fail("PAYMASTER_FINANCE_READ_FAILED");
    while (true) {
        DataStream key, value;
        const auto next = cursor->Next(key, value);
        if (next == DatabaseCursor::Status::DONE) break;
        if (next != DatabaseCursor::Status::MORE || report.days.size() >= 366) return fail("PAYMASTER_FINANCE_INDEX_INVALID");
        try {
            std::string type;
            FinanceDay day;
            ProviderFinanceTotals totals;
            key >> type >> day;
            value >> totals;
            if (!key.empty() || !value.empty() || type != FINANCE_DAY ||
                !ValidFinanceTotals(totals) || day != FinanceDayKey(totals.total.day_start) ||
                totals.total.day_start % PROVIDER_BUDGET_WINDOW_SECONDS != 0) return fail("PAYMASTER_FINANCE_INDEX_INVALID");
            for (size_t i = 0; i < 3; ++i) {
                if (totals.total.day_start >= cutoffs[i] &&
                    !AddProviderFinanceTotals(report.periods[i], totals, error)) return fail("PAYMASTER_FINANCE_INDEX_INVALID");
            }
            report.days.push_back(totals);
        } catch (const std::exception&) { return fail("PAYMASTER_FINANCE_INDEX_INVALID"); }
    }
    if (!query.include_events) return true;
    FinanceCursor page;
    page.genesis = report.metadata.genesis_hash;
    page.provider = report.metadata.provider_id;
    page.period = uint8_t(query.period);
    page.cutoff = cutoff;
    page.revision = report.metadata.revision;
    start = FinancePrefix(FINANCE_TIME);
    if (!query.cursor.empty()) {
        if (query.cursor.size() > 512 || !IsHex(query.cursor)) return fail("PAYMASTER_FINANCE_CURSOR_INVALID");
        try {
            DataStream bytes{ParseHex(query.cursor)};
            FinanceCursor previous;
            bytes >> previous;
            if (!bytes.empty() || previous.version != page.version || previous.genesis != page.genesis ||
                previous.provider != page.provider || previous.period != page.period) return fail("PAYMASTER_FINANCE_CURSOR_INVALID");
            if (previous.cutoff != page.cutoff || previous.revision != page.revision) return fail("PAYMASTER_FINANCE_CURSOR_RESTART_REQUIRED");
            const uint64_t time = ~ReadBE64(previous.position.data());
            if (time > uint64_t(std::numeric_limits<int64_t>::max())) return fail("PAYMASTER_FINANCE_CURSOR_INVALID");
            uint256 event;
            for (size_t i = 0; i < 32; ++i) event.begin()[i] = ~previous.position[8 + i];
            cursor_position = std::make_pair(int64_t(time), event);
            start << previous.position << uint8_t{0}; // strict successor of the fixed-length key
        } catch (const std::exception&) { return fail("PAYMASTER_FINANCE_CURSOR_INVALID"); }
    }
    end = FinancePrefix(FINANCE_TIME);
    FinanceOrder last;
    last.fill(255);
    WriteBE64(last.data(), ~uint64_t(cutoff));
    end << last << uint8_t{0};
    cursor = m_batch->GetNewRangeCursor(start, end);
    if (!cursor) return fail("PAYMASTER_FINANCE_READ_FAILED");
    while (true) {
        DataStream key, value;
        const auto next = cursor->Next(key, value);
        if (next == DatabaseCursor::Status::DONE) break;
        if (next != DatabaseCursor::Status::MORE) return fail("PAYMASTER_FINANCE_INDEX_INVALID");
        try {
            std::string type;
            FinanceOrder position;
            uint256 id;
            ProviderFinanceEvent event;
            key >> type >> position;
            value >> id;
            if (!key.empty() || !value.empty() || type != FINANCE_TIME ||
                ReadPaymasterFinanceEvent(id, event) != DatabaseReadStatus::FOUND || position != FinanceTimeKey(event) ||
                FinanceEventTime(event) < cutoff || event.genesis_hash != page.genesis || event.provider_id != page.provider) return fail("PAYMASTER_FINANCE_INDEX_INVALID");
            if (report.events.size() == query.limit) {
                DataStream bytes;
                bytes << page;
                report.next_cursor = HexStr(bytes);
                break;
            }
            page.position = position;
            report.events.push_back(std::move(event));
        } catch (const std::exception&) { return fail("PAYMASTER_FINANCE_INDEX_INVALID"); }
    }
    return true;
}

bool WalletBatch::ReadPaymasterFinanceLedger(
    DigiDollar::Paymaster::ProviderFinanceLedger& ledger)
{
    return ReadPaymasterFinanceLedgerWithStatus(ledger) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::HasPaymasterFinanceLedger()
{
    return m_batch->Exists(DBKeys::PAYMASTER_FINANCE_LEDGER);
}

bool WalletBatch::WritePaymasterBackupStatus(
    const DigiDollar::Paymaster::ProviderBackupStatus& status,
    bool overwrite)
{
    std::string error;
    // This is a non-blocking reminder, never financial authority. In
    // particular, recording success AFTER BackupWallet copied the database
    // must not make that otherwise current backup's checkpoint obsolete.
    // A material change can include this row in its exact checkpoint journal.
    // Preserve its before-image until replay, including when a legacy wallet
    // has no reminder yet and a status read would create one.
    return DigiDollar::Paymaster::ValidateProviderBackupStatus(status, error) &&
           !PaymasterCheckpointIntentMayBeCommitted(*m_batch) &&
           WriteIC(DBKeys::PAYMASTER_BACKUP_STATUS, status, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterBackupStatusWithStatus(
    DigiDollar::Paymaster::ProviderBackupStatus& status)
{
    std::string error;
    const DatabaseReadStatus read_status = ReadPaymasterVersionedRecord(
        DBKeys::PAYMASTER_BACKUP_STATUS, status);
    if (read_status != DatabaseReadStatus::FOUND) return read_status;
    return DigiDollar::Paymaster::ValidateProviderBackupStatus(status, error)
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterBackupStatus(
    DigiDollar::Paymaster::ProviderBackupStatus& status)
{
    return ReadPaymasterBackupStatusWithStatus(status) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::HasPaymasterBackupStatus()
{
    return m_batch->Exists(DBKeys::PAYMASTER_BACKUP_STATUS);
}

bool WalletBatch::WritePaymasterRestoreGuard(const DigiDollar::Paymaster::ProviderIdentityRecord& identity)
{
    return DigiDollar::Paymaster::ValidateProviderIdentityRecord(identity) &&
           WriteIC(DBKeys::PAYMASTER_RESTORE_GUARD, identity, /*overwrite=*/false);
}

DatabaseReadStatus WalletBatch::ReadPaymasterRestoreGuardWithStatus(DigiDollar::Paymaster::ProviderIdentityRecord& identity)
{
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(DBKeys::PAYMASTER_RESTORE_GUARD, identity);
    if (status != DatabaseReadStatus::FOUND) return status;
    return DigiDollar::Paymaster::ValidateProviderIdentityRecord(identity)
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::WritePaymasterCarrierWithdrawalPlan(
    const DigiDollar::Paymaster::ProviderCarrierWithdrawalPlan& plan,
    bool overwrite)
{
    std::string error;
    return DigiDollar::Paymaster::ValidateProviderCarrierWithdrawalPlan(
               plan, error) &&
           WritePaymasterIC(DBKeys::PAYMASTER_CARRIER_WITHDRAWAL, plan, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterCarrierWithdrawalPlanWithStatus(
    DigiDollar::Paymaster::ProviderCarrierWithdrawalPlan& plan)
{
    std::string error;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        DBKeys::PAYMASTER_CARRIER_WITHDRAWAL, plan);
    if (status != DatabaseReadStatus::FOUND) return status;
    return DigiDollar::Paymaster::ValidateProviderCarrierWithdrawalPlan(
               plan, error)
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterCarrierWithdrawalPlan(
    DigiDollar::Paymaster::ProviderCarrierWithdrawalPlan& plan)
{
    return ReadPaymasterCarrierWithdrawalPlanWithStatus(plan) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::HasPaymasterCarrierWithdrawalPlan()
{
    return m_batch->Exists(DBKeys::PAYMASTER_CARRIER_WITHDRAWAL);
}

bool WalletBatch::ErasePaymasterCarrierWithdrawalPlan()
{
    return ErasePaymasterIC(DBKeys::PAYMASTER_CARRIER_WITHDRAWAL);
}

bool WalletBatch::WritePaymasterAnnouncementSequence(uint64_t sequence, bool overwrite)
{
    if (sequence == 0) return false;
    return WritePaymasterIC(DBKeys::PAYMASTER_ANNOUNCE_SEQ, sequence, overwrite);
}

bool WalletBatch::ReadPaymasterAnnouncementSequence(uint64_t& sequence)
{
    return ReadPaymasterAnnouncementSequenceWithStatus(sequence) == DatabaseReadStatus::FOUND;
}

DatabaseReadStatus WalletBatch::ReadPaymasterAnnouncementSequenceWithStatus(uint64_t& sequence)
{
    const auto status = m_batch->ReadWithStatus(DBKeys::PAYMASTER_ANNOUNCE_SEQ, sequence);
    return status == DatabaseReadStatus::FOUND && sequence == 0 ? DatabaseReadStatus::READ_ERROR : status;
}

bool WalletBatch::WritePaymasterResult(const DigiDollar::Paymaster::PaymasterResult& result,
                                       bool overwrite)
{
    std::string error;
    if (!DigiDollar::Paymaster::ValidatePaymasterResultShape(result, error)) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_RESULT, result.commit_key), result, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterResultWithStatus(
    const uint256& commit_key,
    DigiDollar::Paymaster::PaymasterResult& result)
{
    std::string error;
    if (commit_key.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_RESULT, commit_key), result);
    if (status != DatabaseReadStatus::FOUND) return status;
    return result.commit_key == commit_key &&
                   DigiDollar::Paymaster::ValidatePaymasterResultShape(result,
                                                                       error)
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterResult(
    const uint256& commit_key,
    DigiDollar::Paymaster::PaymasterResult& result)
{
    return ReadPaymasterResultWithStatus(commit_key, result) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::HasPaymasterResult(const uint256& commit_key)
{
    return !commit_key.IsNull() &&
           m_batch->Exists(std::make_pair(DBKeys::PAYMASTER_RESULT, commit_key));
}

bool WalletBatch::ErasePaymasterResult(const uint256& commit_key)
{
    return ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_RESULT, commit_key));
}

bool WalletBatch::WritePaymasterReliability(
    const DigiDollar::Paymaster::PaymasterReliabilityRecord& record,
    bool overwrite)
{
    if (!DigiDollar::Paymaster::ValidateReliabilityRecord(record)) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_RELIABILITY, record.provider_id), record, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterReliabilityWithStatus(
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    DigiDollar::Paymaster::PaymasterReliabilityRecord& record)
{
    if (provider_id.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_RELIABILITY, provider_id), record);
    if (status != DatabaseReadStatus::FOUND) return status;
    return record.provider_id == provider_id &&
                   DigiDollar::Paymaster::ValidateReliabilityRecord(record)
               ? DatabaseReadStatus::FOUND
               : DatabaseReadStatus::READ_ERROR;
}

bool WalletBatch::ReadPaymasterReliability(
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    DigiDollar::Paymaster::PaymasterReliabilityRecord& record)
{
    return ReadPaymasterReliabilityWithStatus(provider_id, record) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ListPaymasterReliability(
    std::vector<DigiDollar::Paymaster::PaymasterReliabilityRecord>& records)
{
    records.clear();
    DataStream prefix;
    prefix << DBKeys::PAYMASTER_RELIABILITY;
    std::unique_ptr<DatabaseCursor> cursor = m_batch->GetNewPrefixCursor(prefix);
    if (!cursor) return false;
    while (true) {
        DataStream key;
        DataStream value;
        const DatabaseCursor::Status status = cursor->Next(key, value);
        if (status == DatabaseCursor::Status::DONE) break;
        if (status == DatabaseCursor::Status::FAIL) return false;
        try {
            std::string type;
            DigiDollar::Paymaster::PaymasterId provider_id;
            DigiDollar::Paymaster::PaymasterReliabilityRecord record;
            key >> type >> provider_id;
            value >> record;
            if (type != DBKeys::PAYMASTER_RELIABILITY || record.provider_id != provider_id ||
                !DigiDollar::Paymaster::ValidateReliabilityRecord(record)) return false;
            records.push_back(std::move(record));
        } catch (const std::ios_base::failure&) {
            return false;
        }
    }
    return true;
}

bool WalletBatch::ErasePaymasterReliability(const DigiDollar::Paymaster::PaymasterId& provider_id)
{
    return !provider_id.IsNull() && ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_RELIABILITY, provider_id));
}

bool WalletBatch::WritePaymasterEquivocationEvidence(
    const DigiDollar::Paymaster::PaymasterEquivocationEvidence& evidence,
    bool overwrite)
{
    return DigiDollar::Paymaster::ValidateEquivocationEvidence(evidence) &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_EQUIVOCATION, evidence.evidence_id),
                   evidence, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterEquivocationEvidence(
    const uint256& evidence_id,
    DigiDollar::Paymaster::PaymasterEquivocationEvidence& evidence)
{
    if (evidence_id.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_EQUIVOCATION, evidence_id), evidence);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (evidence.evidence_id != evidence_id ||
        !DigiDollar::Paymaster::ValidateEquivocationEvidence(evidence)) {
        return DatabaseReadStatus::READ_ERROR;
    }
    return DatabaseReadStatus::FOUND;
}

bool WalletBatch::WritePaymasterPendingEquivocation(
    const DigiDollar::Paymaster::PaymasterEquivocationEvidence& evidence,
    bool overwrite)
{
    return DigiDollar::Paymaster::ValidateEquivocationEvidence(evidence) &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_EQUIVOCATION_PENDING,
                                  evidence.provider_id),
                   evidence, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterPendingEquivocation(
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    DigiDollar::Paymaster::PaymasterEquivocationEvidence& evidence)
{
    if (provider_id.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_EQUIVOCATION_PENDING, provider_id),
        evidence);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (evidence.provider_id != provider_id ||
        !DigiDollar::Paymaster::ValidateEquivocationEvidence(evidence)) {
        return DatabaseReadStatus::READ_ERROR;
    }
    return DatabaseReadStatus::FOUND;
}

DatabaseReadStatus WalletBatch::ListPaymasterPendingEquivocations(
    std::vector<DigiDollar::Paymaster::PaymasterEquivocationEvidence>& evidence)
{
    using DigiDollar::Paymaster::PaymasterEquivocationEvidence;
    evidence.clear();
    DataStream prefix;
    prefix << DBKeys::PAYMASTER_EQUIVOCATION_PENDING;
    std::unique_ptr<DatabaseCursor> cursor = m_batch->GetNewPrefixCursor(prefix);
    if (!cursor) return DatabaseReadStatus::READ_ERROR;
    while (true) {
        DataStream key;
        DataStream value;
        const DatabaseCursor::Status status = cursor->Next(key, value);
        if (status == DatabaseCursor::Status::DONE) break;
        if (status == DatabaseCursor::Status::FAIL) {
            evidence.clear();
            return DatabaseReadStatus::READ_ERROR;
        }
        try {
            std::string type;
            DigiDollar::Paymaster::PaymasterId provider_id;
            PaymasterEquivocationEvidence candidate;
            key >> type >> provider_id;
            value >> candidate;
            if (!key.empty() || !value.empty() ||
                type != DBKeys::PAYMASTER_EQUIVOCATION_PENDING ||
                provider_id.IsNull() || candidate.provider_id != provider_id ||
                !DigiDollar::Paymaster::ValidateEquivocationEvidence(candidate)) {
                evidence.clear();
                return DatabaseReadStatus::READ_ERROR;
            }
            evidence.push_back(std::move(candidate));
        } catch (const std::ios_base::failure&) {
            evidence.clear();
            return DatabaseReadStatus::READ_ERROR;
        }
    }
    return evidence.empty() ? DatabaseReadStatus::NOT_FOUND : DatabaseReadStatus::FOUND;
}

bool WalletBatch::ErasePaymasterPendingEquivocation(
    const DigiDollar::Paymaster::PaymasterId& provider_id)
{
    return !provider_id.IsNull() &&
           ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_EQUIVOCATION_PENDING,
                                  provider_id));
}

bool WalletBatch::WritePaymasterProviderBlock(
    const DigiDollar::Paymaster::PaymasterProviderBlock& block,
    bool overwrite)
{
    return DigiDollar::Paymaster::ValidateProviderBlock(block) &&
           WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_PROVIDER_BLOCK, block.provider_id),
                   block, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterProviderBlock(
    const DigiDollar::Paymaster::PaymasterId& provider_id,
    DigiDollar::Paymaster::PaymasterProviderBlock& block)
{
    if (provider_id.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = m_batch->ReadWithStatus(
        std::make_pair(DBKeys::PAYMASTER_PROVIDER_BLOCK, provider_id), block);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (block.provider_id != provider_id ||
        !DigiDollar::Paymaster::ValidateProviderBlock(block)) {
        return DatabaseReadStatus::READ_ERROR;
    }
    return DatabaseReadStatus::FOUND;
}

bool WalletBatch::ListPaymasterProviderBlocks(
    std::vector<DigiDollar::Paymaster::PaymasterProviderBlock>& blocks)
{
    blocks.clear();
    DataStream prefix;
    prefix << DBKeys::PAYMASTER_PROVIDER_BLOCK;
    std::unique_ptr<DatabaseCursor> cursor = m_batch->GetNewPrefixCursor(prefix);
    if (!cursor) return false;
    while (true) {
        DataStream key;
        DataStream value;
        const DatabaseCursor::Status status = cursor->Next(key, value);
        if (status == DatabaseCursor::Status::DONE) break;
        if (status == DatabaseCursor::Status::FAIL) return false;
        try {
            std::string type;
            DigiDollar::Paymaster::PaymasterId provider_id;
            DigiDollar::Paymaster::PaymasterProviderBlock block;
            key >> type >> provider_id;
            value >> block;
            if (type != DBKeys::PAYMASTER_PROVIDER_BLOCK || block.provider_id != provider_id ||
                !DigiDollar::Paymaster::ValidateProviderBlock(block)) return false;
            blocks.push_back(std::move(block));
        } catch (const std::ios_base::failure&) {
            return false;
        }
    }
    return true;
}

bool WalletBatch::WritePaymasterOutcomeMarker(
    const DigiDollar::Paymaster::PaymasterOutcomeMarker& marker,
    bool overwrite)
{
    if (marker.version != DigiDollar::Paymaster::PaymasterOutcomeMarker::CURRENT_VERSION ||
        marker.attempt_id.IsNull() || marker.provider_id.IsNull() || marker.observed_at <= 0 ||
        static_cast<uint8_t>(marker.outcome) >
            static_cast<uint8_t>(DigiDollar::Paymaster::ReliabilityOutcome::AVAILABILITY_TIMEOUT)) return false;
    return WritePaymasterIC(std::make_pair(DBKeys::PAYMASTER_OUTCOME, marker.attempt_id), marker, overwrite);
}

DatabaseReadStatus WalletBatch::ReadPaymasterOutcomeMarkerWithStatus(
    const uint256& attempt_id,
    DigiDollar::Paymaster::PaymasterOutcomeMarker& marker)
{
    using namespace DigiDollar::Paymaster;
    if (attempt_id.IsNull()) return DatabaseReadStatus::READ_ERROR;
    const DatabaseReadStatus status = ReadPaymasterVersionedRecord(
        std::make_pair(DBKeys::PAYMASTER_OUTCOME, attempt_id), marker);
    if (status != DatabaseReadStatus::FOUND) return status;
    if (marker.attempt_id != attempt_id || marker.provider_id.IsNull() ||
        marker.observed_at <= 0 ||
        static_cast<uint8_t>(marker.outcome) >
            static_cast<uint8_t>(ReliabilityOutcome::AVAILABILITY_TIMEOUT)) {
        return DatabaseReadStatus::READ_ERROR;
    }
    return DatabaseReadStatus::FOUND;
}

bool WalletBatch::ReadPaymasterOutcomeMarker(
    const uint256& attempt_id,
    DigiDollar::Paymaster::PaymasterOutcomeMarker& marker)
{
    return ReadPaymasterOutcomeMarkerWithStatus(attempt_id, marker) ==
           DatabaseReadStatus::FOUND;
}

bool WalletBatch::ErasePaymasterOutcomeMarker(const uint256& attempt_id)
{
    return ErasePaymasterIC(std::make_pair(DBKeys::PAYMASTER_OUTCOME, attempt_id));
}

} // namespace wallet
