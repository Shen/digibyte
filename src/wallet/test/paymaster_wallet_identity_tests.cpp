// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Persistent provider-identity ownership and signing tests. */

#include <boost/test/unit_test.hpp>

#include <chainparams.h>
#include <hash.h>
#include <index/txindex.h>
#include <interfaces/chain.h>
#include <key.h>
#include <netbase.h>
#include <paymaster/directory.h>
#include <paymaster/error.h>
#include <paymaster/manager.h>
#include <paymaster/wire.h>
#include <rpc/request.h>
#include <rpc/util.h>
#include <script/standard.h>
#include <scheduler.h>
#include <streams.h>
#include <test/util/logging.h>
#include <test/util/index.h>
#include <util/readwritefile.h>
#include <util/time.h>
#include <validationinterface.h>
#include <wallet/context.h>
#include <wallet/digidollarwallet.h>
#include <wallet/paymasteridentity.h>
#include <wallet/paymasterapplication.h>
#include <wallet/paymasterfinance.h>
#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterprovider.h>
#include <wallet/spend.h>
#include <wallet/paymasterintegration.h>
#include <wallet/paymasterservice.h>
#include <wallet/paymasterconfiguration.h>
#include <wallet/paymasterproviderops.h>
#include <wallet/paymasterpool.h>
#include <wallet/paymasterstore.h>
#include <wallet/rpc/paymaster.h>
#include <wallet/rpc/paymaster_internal.h>
#include <wallet/rpc/paymaster_results.h>
#include <wallet/test/paymaster_chain.h>
#include <wallet/test/paymaster_checkpoint.h>
#include <wallet/test/util.h>
#include <wallet/test/wallet_test_fixture.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>
#include <paymaster/finance.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <utility>

namespace wallet {
using namespace DigiDollar::Paymaster;

namespace {
// SQLite can report both a failed read and a false Exists result for the same
// row. Writes remain available, so treating this as absence would erase money
// accounting rather than merely failing a database operation.
class UnreadablePaymasterDatabase : public MockableDatabase
{
    class Batch : public MockableBatch {
        UnreadablePaymasterDatabase& m_db;
        bool Fails(const DataStream& key) const
        {
            DataStream expected;
            expected << m_db.unreadable;
            return !m_db.unreadable.empty() && key.size() == expected.size() &&
                std::equal(key.begin(), key.end(), expected.begin());
        }
        DatabaseReadStatus ReadKey(DataStream&& key, DataStream& value) override
        {
            DataStream decoded{key};
            std::string type;
            decoded >> type;
            if (type == "pmpoolhistory") ++m_db.history_reads;
            if (Fails(key)) { ++m_db.failed_reads; return DatabaseReadStatus::READ_ERROR; }
            const auto row = m_db.m_records.find(SerializeData{key.begin(), key.end()});
            if (row == m_db.m_records.end()) return DatabaseReadStatus::NOT_FOUND;
            value.clear();
            value.write(row->second);
            return DatabaseReadStatus::FOUND;
        }
        bool HasKey(DataStream&& key) override
        {
            if (Fails(key)) return false;
            return m_db.m_records.count(SerializeData{key.begin(), key.end()}) != 0;
        }
    public:
        explicit Batch(UnreadablePaymasterDatabase& db) : MockableBatch(db.m_records, db.m_pass), m_db(db) {}
    };
public:
    std::string unreadable;
    size_t failed_reads{0};
    size_t history_reads{0};
    std::unique_ptr<DatabaseBatch> MakeBatch(bool = true) override { return std::make_unique<Batch>(*this); }
};

class CountingPaymasterDatabase : public MockableDatabase
{
public:
    size_t batches{0};
    std::unique_ptr<DatabaseBatch> MakeBatch(bool flush_on_close = true) override
    {
        ++batches;
        return MockableDatabase::MakeBatch(flush_on_close);
    }
};

class ObservedBackupDatabase : public MockableDatabase
{
public:
    std::function<void()> on_backup;
    bool Backup(const std::string& destination) const override
    {
        if (on_backup) on_backup();
        return MockableDatabase::Backup(destination);
    }
};

class ScopedPaymasterMockTime
{
public:
    explicit ScopedPaymasterMockTime(int64_t now)
        : m_previous{GetMockTime()}
    {
        SetMockTime(now);
    }

    ~ScopedPaymasterMockTime()
    {
        SetMockTime(m_previous);
    }

private:
    const std::chrono::seconds m_previous;
};

//! Records without the disposable conflict-scan progress rows.
MockableData WithoutConflictScanProgress(MockableData records)
{
    DataStream prefix;
    prefix << std::string{"pmconflictscan"};
    for (auto it = records.begin(); it != records.end();) {
        const auto& key = it->first;
        const bool progress = key.size() >= prefix.size() &&
                              std::equal(prefix.begin(), prefix.end(), key.begin());
        it = progress ? records.erase(it) : std::next(it);
    }
    return records;
}

class ScopedRefillTxIndex
{
public:
    explicit ScopedRefillTxIndex(node::NodeContext& node)
    {
        BOOST_REQUIRE(!g_txindex);
        auto index = std::make_unique<TxIndex>(interfaces::MakeChain(node), 1 << 20, true);
        BOOST_REQUIRE(index->Init());
        BOOST_REQUIRE(index->StartBackgroundSync());
        IndexWaitSynced(*index);
        g_txindex = std::move(index);
    }

    ~ScopedRefillTxIndex()
    {
        g_txindex->Stop();
        g_txindex.reset();
    }
};

// Direct maintenance tests use the same durable approvals as the scheduler.
// Passing an in-memory policy alone must not grant a new funding signature.
void ApproveRefillExecution(CWallet& wallet, ProviderLiquidityPolicy& policy, FundingModel model)
{
    std::string error;
    ProviderPolicy offer;
    if (!GetPaymasterProviderPolicy(wallet, offer)) {
        offer.funding_models = model == FundingModel::USER_PAID ? FUNDING_MODEL_USER_PAID : FUNDING_MODEL_SPONSORED;
        offer.fee_rate_bps = model == FundingModel::USER_PAID ? 50 : 0;
        offer.min_payment = DDCents{100};
        offer.max_payment = DDCents{1000000};
        offer.maximum_network_fee = DGBSatoshis{20000000};
    }
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderPolicy(wallet, offer, policy.updated_at, error), error);
    FundingSafetyLimits limits;
    limits.maximum_network_fee_per_transaction = DGBSatoshis{20000000};
    limits.maximum_reserved_network_fee = DGBSatoshis{40000000};
    limits.maximum_network_fee_per_hour = DGBSatoshis{100000000};
    limits.maximum_network_fee_per_day = DGBSatoshis{200000000};
    limits.maximum_completed_per_hour = 100;
    limits.maximum_completed_per_day = 1000;
    ProviderSafetyPolicy safety;
    if (PolicyAllowsFundingModel(offer, FundingModel::USER_PAID)) safety.user_paid = limits;
    if (PolicyAllowsFundingModel(offer, FundingModel::SPONSORED)) safety.public_sponsored = limits;
    safety.maximum_active_quotes_total = 16;
    safety.maximum_active_quotes_per_netgroup = 4;
    safety.maximum_active_quotes_per_recipient = 2;
    safety.maximum_quote_requests_per_netgroup_per_minute = 16;
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderSafetyPolicy(wallet, safety, policy.updated_at, error), error);
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderEnabled(wallet, true, policy.updated_at, error), error);
    if (model == FundingModel::USER_PAID) {
        policy.target_admission_carriers = 3;
        policy.target_operational_carriers = 1;
    }
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderLiquidityPolicy(wallet, policy, policy.updated_at, error), error);
}

/** Authentic shortened provider-settings v1 disk shape. */
struct ProviderSettingsV1 {
    uint16_t version{1};
    bool enabled{false};
    uint256 policy_hash;
    int64_t updated_at{0};

    SERIALIZE_METHODS(ProviderSettingsV1, obj)
    {
        READWRITE(obj.version, obj.enabled, obj.policy_hash, obj.updated_at);
    }
};

/** Authentic client-policy disk layout before percentage limits were added. */
struct ClientSafetyPolicyV1 {
    uint16_t version{1};
    DDCents maximum_service_fee_per_transaction{100};
    DDCents maximum_service_fee_per_day{1000};
    int64_t updated_at{100};

    SERIALIZE_METHODS(ClientSafetyPolicyV1, obj)
    {
        READWRITE(obj.version, obj.maximum_service_fee_per_transaction,
                  obj.maximum_service_fee_per_day, obj.updated_at);
    }
};

/** Raw current-version shape used to prove that an out-of-range mode fails
 * closed while reading the wallet database. ProviderSettings itself refuses
 * to serialize such a value. */
struct RawProviderSettingsV2 {
    uint16_t version{ProviderSettings::CURRENT_VERSION};
    bool enabled{false};
    uint256 policy_hash;
    int64_t updated_at{0};
    uint8_t operation_mode{0};
    bool autostart{false};

    SERIALIZE_METHODS(RawProviderSettingsV2, obj)
    {
        READWRITE(obj.version, obj.enabled, obj.policy_hash, obj.updated_at,
                  obj.operation_mode, obj.autostart);
    }
};
} // namespace

BOOST_FIXTURE_TEST_SUITE(paymaster_wallet_identity_tests, WalletTestingSetup)

BOOST_AUTO_TEST_CASE(policy_setters_never_initialize_over_unreadable_accounting)
{
    SyncWithValidationInterfaceQueue();
    auto owned = std::make_unique<UnreadablePaymasterDatabase>();
    auto& db = *owned;
    CWallet wallet{m_node.chain.get(), "unreadable-accounting", std::move(owned)};
    LOCK(wallet.cs_wallet);
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    wallet.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Read failure", 1000, identity, error));
    ProviderLiquidityPolicy liquidity;
    liquidity.paid_maintenance_approved = true;
    liquidity.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
    liquidity.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
    liquidity.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
    liquidity.updated_at = 1000;
    ApproveRefillExecution(wallet, liquidity, FundingModel::USER_PAID);
    ClientSafetyPolicy client;
    client.maximum_service_fee_per_transaction = DDCents{100};
    client.maximum_service_fee_per_day = DDCents{1000};
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(wallet, client, 1000, error));
    WalletBatch batch{db};
    ProviderSafetyPolicy safety;
    ProviderBudgetLedger budget;
    BOOST_REQUIRE(batch.ReadPaymasterProviderSafetyPolicy(safety));
    BOOST_REQUIRE(batch.ReadPaymasterProviderBudgetLedger(budget));
    ProviderBudgetReservation spent;
    spent.commit_key = GetRandHash();
    spent.recipient_bucket = GetRandHash();
    spent.netgroup_bucket = GetRandHash();
    spent.network_fee = DGBSatoshis{10000};
    spent.state = BudgetReservationState::SPENT;
    spent.reserved_at = spent.updated_at = 1000;
    budget.reservations.push_back(spent);
    BOOST_REQUIRE(batch.WritePaymasterProviderBudgetLedger(budget));
    ClientFeeLedger fees;
    fees.accounting_time_high_water = 1000;
    fees.reservations.push_back({ClientFeeReservation::CURRENT_VERSION, GetRandHash(), DDCents{30}, BudgetReservationState::SPENT, 1000, 1000});
    BOOST_REQUIRE(batch.WritePaymasterClientFeeLedger(fees));
    ProviderMaintenanceLedger maintenance;
    maintenance.accounting_time_high_water = 1000;
    ProviderMaintenanceRecord planned;
    planned.operation_id = GetRandHash(); planned.plan_id = GetRandHash();
    planned.kind = ProviderMaintenanceKind::REPLENISH_DGB;
    planned.maximum_fee = DGBSatoshis{10000};
    planned.created_at = planned.updated_at = 1000;
    ProviderMaintenanceOutput output;
    output.script_pub_key = identity.identity_script;
    output.dgb_value = DGBSatoshis{20000000};
    planned.outputs = {output};
    maintenance.records.push_back(planned);
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(maintenance));
    ProviderPoolEntry entry;
    entry.outpoint = COutPoint{GetRandHash(), 0};
    entry.script_pub_key = identity.identity_script;
    entry.dgb_value = DGBSatoshis{20000000};
    entry.state = PoolEntryState::RESERVED;
    entry.reservation_id = planned.operation_id;
    entry.updated_at = 1000;
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({entry}));
    for (const auto& key : {DBKeys::PAYMASTER_PROVIDER_BUDGET, DBKeys::PAYMASTER_PROVIDER_SAFETY,
             DBKeys::PAYMASTER_MAINTENANCE_LEDGER, DBKeys::PAYMASTER_LIQUIDITY_POLICY,
             DBKeys::PAYMASTER_CLIENT_FEES, DBKeys::PAYMASTER_CLIENT_SAFETY, DBKeys::PAYMASTER_PROVIDER_POOL}) {
        const auto before = db.m_records;
        db.unreadable = key;
        db.failed_reads = 0;
        bool result;
        if (key == DBKeys::PAYMASTER_PROVIDER_BUDGET || key == DBKeys::PAYMASTER_PROVIDER_SAFETY)
            result = SetPaymasterProviderSafetyPolicy(wallet, safety, 1000, error);
        else if (key == DBKeys::PAYMASTER_MAINTENANCE_LEDGER || key == DBKeys::PAYMASTER_LIQUIDITY_POLICY)
            result = SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 1000, error);
        else if (key == DBKeys::PAYMASTER_CLIENT_FEES || key == DBKeys::PAYMASTER_CLIENT_SAFETY)
            result = SetPaymasterClientSafetyPolicy(wallet, client, 1000, error);
        else result = SetPaymasterProviderPoolEntries(wallet, {}, error);
        BOOST_CHECK_MESSAGE(!result, key);
        BOOST_CHECK_GT(db.failed_reads, 0U);
        BOOST_CHECK(db.m_records == before); // Includes the independent checkpoint row.
        db.unreadable.clear();
        BOOST_REQUIRE_MESSAGE(CheckPaymasterCheckpoint(db, error), error);
    }
    BOOST_REQUIRE(SetPaymasterProviderSafetyPolicy(wallet, safety, 1000, error));
    BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 1000, error));
    BOOST_REQUIRE(SetPaymasterClientSafetyPolicy(wallet, client, 1000, error));
    ProviderBudgetLedger retained;
    ClientFeeLedger retained_fees;
    ProviderMaintenanceLedger retained_maintenance;
    BOOST_REQUIRE(batch.ReadPaymasterProviderBudgetLedger(retained));
    BOOST_REQUIRE(batch.ReadPaymasterClientFeeLedger(retained_fees));
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(retained_maintenance));
    BOOST_CHECK((HashWriter{} << retained).GetHash() == (HashWriter{} << budget).GetHash());
    BOOST_CHECK((HashWriter{} << retained_fees).GetHash() == (HashWriter{} << fees).GetHash());
    BOOST_CHECK((HashWriter{} << retained_maintenance).GetHash() == (HashWriter{} << maintenance).GetHash());
    // Absence is a distinct failure from READ_ERROR: an enrolled policy must
    // never turn a missing history row into fresh financial authority.
    const auto complete = db.m_records;
    for (const auto& key : {DBKeys::PAYMASTER_PROVIDER_BUDGET, DBKeys::PAYMASTER_PROVIDER_SAFETY,
             DBKeys::PAYMASTER_MAINTENANCE_LEDGER, DBKeys::PAYMASTER_CLIENT_FEES,
             DBKeys::PAYMASTER_CLIENT_SAFETY}) {
        auto raw = db.MakeBatch();
        BOOST_REQUIRE(raw->Erase(key));
        const auto missing = db.m_records;
        bool result;
        if (key == DBKeys::PAYMASTER_PROVIDER_BUDGET || key == DBKeys::PAYMASTER_PROVIDER_SAFETY)
            result = SetPaymasterProviderSafetyPolicy(wallet, safety, 1000, error);
        else if (key == DBKeys::PAYMASTER_MAINTENANCE_LEDGER || key == DBKeys::PAYMASTER_LIQUIDITY_POLICY)
            result = SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 1000, error);
        else result = SetPaymasterClientSafetyPolicy(wallet, client, 1000, error);
        BOOST_CHECK_MESSAGE(!result, key);
        if (key == DBKeys::PAYMASTER_MAINTENANCE_LEDGER) {
            BOOST_CHECK(!paymaster_app::RunAutomaticDGBReplenishment(wallet, liquidity, 1, 1, error));
            BOOST_CHECK(!paymaster_app::RunAutomaticCarrierReplenishment(wallet, liquidity, 1, 1, error));
        }
        BOOST_CHECK(db.m_records == missing);
        db.m_records = complete;
        BOOST_REQUIRE_MESSAGE(CheckPaymasterCheckpoint(db, error), error);
    }
}

BOOST_AUTO_TEST_CASE(background_service_contains_invalid_maintenance)
{
    SyncWithValidationInterfaceQueue();
    for (const bool unsupported_version : {false, true}) {
        CWallet provider{m_node.chain.get(), "invalid-maintenance", CreateMockableWalletDatabase()};
        ProviderIdentityRecord identity;
        std::string error;
        {
            LOCK(provider.cs_wallet);
            provider.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            provider.SetupDescriptorScriptPubKeyMans();
            BOOST_REQUIRE(CreatePaymasterIdentity(provider, "Review provider", 100, identity, error));
            ProviderSettings settings;
            settings.enabled = true;
            settings.operation_mode = ProviderOperationMode::AUTOMATIC;
            settings.policy_hash = uint256::ONE;
            settings.updated_at = 100;
            BOOST_REQUIRE(WalletBatch{provider.GetDatabase()}.WritePaymasterSettings(settings));
            DataStream key, value;
            key << std::string{"pmmaintenance"};
            if (unsupported_version) value << uint16_t{0xffff};
            else value << uint8_t{0xff};
            GetMockableDatabase(provider).m_records[SerializeData{key.begin(), key.end()}] =
                SerializeData{value.begin(), value.end()};
        }
        BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(provider, error), error);
        Manager manager{true};
        BOOST_REQUIRE(manager.StartProvider(provider.GetName(), identity.provider_id));
        WalletContext context;
        context.chain = m_node.chain.get();
        context.args = m_node.args;
        context.paymaster = &manager;
        const auto records = GetMockableDatabase(provider).m_records;
        size_t messages{0};
        DebugLogHelper log{"Paymaster background work paused", [&](const std::string* line) {
            if (line) ++messages;
            return false;
        }};
        for (int tick = 0; tick < 2; ++tick) {
            BOOST_CHECK_NO_THROW(RunPaymasterProviderServiceCycle(context, provider));
            const auto status = manager.GetProviderServiceStatus(provider.GetName());
            BOOST_CHECK(status.state == ProviderServiceState::WAITING_FOR_READINESS);
            BOOST_CHECK_EQUAL(status.last_error, "PAYMASTER_INVALID_MAINTENANCE_LEDGER");
            BOOST_CHECK(GetMockableDatabase(provider).m_records == records);
        }
        BOOST_CHECK_EQUAL(messages, 1U);
    }
}

BOOST_AUTO_TEST_CASE(background_failure_isolates_wallets_and_scheduler)
{
    class ThrowingDatabase final : public MockableDatabase {
    public:
        bool fail{false};
        std::unique_ptr<DatabaseBatch> MakeBatch(bool flush = true) override
        {
            if (fail) throw std::runtime_error("injected database failure");
            return MockableDatabase::MakeBatch(flush);
        }
    };
    SyncWithValidationInterfaceQueue();
    auto database = std::make_unique<ThrowingDatabase>();
    auto& broken_database = *database;
    CWallet broken{m_node.chain.get(), "broken-background", std::move(database)};
    CWallet healthy{m_node.chain.get(), "healthy-background", CreateMockableWalletDatabase()};
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    for (CWallet* provider : {&broken, &healthy}) {
        LOCK(provider->cs_wallet);
        provider->SetLastBlockProcessed(*m_node.chain->getHeight(),
                                       m_node.chain->getBlockHash(*m_node.chain->getHeight()));
        provider->SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider->SetupDescriptorScriptPubKeyMans();
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(*provider, provider->GetName(), 100, identity, error));
        ProviderSettings settings;
        settings.enabled = true;
        settings.operation_mode = ProviderOperationMode::MANUAL;
        settings.policy_hash = uint256::ONE;
        settings.updated_at = 100;
        BOOST_REQUIRE(WalletBatch{provider->GetDatabase()}.WritePaymasterSettings(settings));
        BOOST_REQUIRE(manager.StartProvider(provider->GetName(), identity.provider_id));
        context.wallets.emplace_back(provider, [](CWallet*) {});
    }
    broken_database.fail = true;
    CScheduler scheduler;
    int ticks{0};
    for (int i = 0; i < 2; ++i) {
        scheduler.scheduleFromNow([&] {
            RunPaymasterProviderServices(context);
            RunPeriodicPaymasterMaintenance(context, 200);
            ++ticks;
        }, std::chrono::milliseconds{0});
    }
    bool subsequent_task{false};
    scheduler.scheduleFromNow([&] { subsequent_task = true; }, std::chrono::milliseconds{0});
    scheduler.StopWhenDrained();
    BOOST_CHECK_NO_THROW(scheduler.serviceQueue());
    broken_database.fail = false;
    BOOST_CHECK_EQUAL(ticks, 2);
    BOOST_CHECK(subsequent_task);
    BOOST_CHECK(manager.GetProviderServiceStatus(broken.GetName()).state == ProviderServiceState::FAULT);
    BOOST_CHECK_EQUAL(manager.GetProviderServiceStatus(broken.GetName()).last_error,
                      "PAYMASTER_AUTOMATIC_SERVICE_ERROR");
    BOOST_CHECK(manager.GetProviderServiceStatus(healthy.GetName()).state == ProviderServiceState::MANUAL);

    // A failed request must not fall through to another signing/mutation step.
    bool continued{false};
    BOOST_CHECK(!RunPaymasterBackgroundWork(context, broken, [&] {
        throw ApplicationError(ErrorKind::REJECTED, "PAYMASTER_SAFETY_LIMIT_EXHAUSTED");
        continued = true;
    }));
    BOOST_CHECK(!continued);
    BOOST_CHECK(manager.GetProviderServiceStatus(broken.GetName()).state == ProviderServiceState::DRAIN_ONLY);
}

BOOST_AUTO_TEST_CASE(periodic_transport_expiry_depends_only_on_evidence_scans)
{
    SyncWithValidationInterfaceQueue();
    auto database = std::make_unique<UnreadablePaymasterDatabase>();
    auto& faulty = *database;
    CWallet broken{m_node.chain.get(), "expiry-maintenance", std::move(database)};
    CWallet healthy{m_node.chain.get(), "expiry-healthy", CreateMockableWalletDatabase()};
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    ProviderIdentityRecord identity;
    std::string error;
    {
        LOCK(broken.cs_wallet);
        broken.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        broken.SetupDescriptorScriptPubKeyMans();
        BOOST_REQUIRE(CreatePaymasterIdentity(broken, "Expiry", 100, identity, error));
    }
    context.wallets.emplace_back(&broken, [](CWallet*) {});
    context.wallets.emplace_back(&healthy, [](CWallet*) {});

    constexpr int64_t now{1000};
    PaymasterQuoteRequest request;
    request.intent.provider_id = identity.provider_id;
    request.intent.request_id = "550e8400-e29b-41d4-a716-446655440091";
    request.intent.session_id = uint256S("a001");
    BOOST_REQUIRE(manager.QueueOutboundDirectMessage(1, uint256S("a002"), 100,
        DirectPayload{request}, now));
    PaymasterQuoteResponse response;
    response.request_id = request.intent.request_id;
    response.session_id = request.intent.session_id;
    response.quote.provider_id = identity.provider_id;
    response.quote.intent_hash = uint256S("a003"); // Does not match the local request.
    BOOST_REQUIRE(manager.EnqueueNetworkDirectMessage(1, uint256S("a004"), 100,
        DirectPayload{response}, now, 1, {}, DirectAdmissionClass::RESPONSE) == DirectEnqueueResult::ACCEPTED);
    BOOST_CHECK(manager.LeaseQuoteResponses(response.request_id, response.session_id,
        identity.provider_id, GetPaymentIntentHash(request.intent), 2).Messages().empty());

    faulty.unreadable = "pmmaintenance";
    const int64_t after{now + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1};
    RunPeriodicPaymasterMaintenance(context, after);
    BOOST_CHECK_GT(faulty.failed_reads, 0U);
    BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
    BOOST_CHECK_EQUAL(manager.OutboundDirectMessageCount(), 0U);

    // An actual evidence-read failure keeps candidates, but not unrelated
    // expired requests. Repair permits the next pass to finish the cleanup.
    BOOST_REQUIRE(manager.EnqueueDirectMessage(2, uint256S("a005"), 100,
        DirectPayload{response}, after));
    BOOST_REQUIRE(manager.EnqueueDirectMessage(3, uint256S("a006"), 100,
        DirectPayload{request}, after));
    faulty.unreadable.clear();
    // A corrupt authoritative session inventory prevents an evidence scan.
    DataStream key, value;
    key << std::make_pair(std::string{"pmsession"}, request.intent.request_id);
    value << uint16_t{0xffff};
    faulty.m_records[SerializeData{key.begin(), key.end()}] = SerializeData{value.begin(), value.end()};
    const int64_t later{after + DIRECT_REPLAY_TTL_SECONDS + MAX_DIRECT_MESSAGE_TTL_SECONDS + 1};
    RunPeriodicPaymasterMaintenance(context, later);
    BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 1U);
    faulty.m_records.erase(SerializeData{key.begin(), key.end()});
    faulty.unreadable.clear();
    RunPeriodicPaymasterMaintenance(context, later + 1);
    BOOST_CHECK_EQUAL(manager.DirectMessageCount(), 0U);
}

BOOST_AUTO_TEST_CASE(provider_funding_preserves_unknown_amounts_and_readiness)
{
    SyncWithValidationInterfaceQueue();
    auto database = std::make_unique<UnreadablePaymasterDatabase>();
    auto& faulty = *database;
    CWallet wallet{m_node.chain.get(), "funding-observation", std::move(database)};
    LOCK(wallet.cs_wallet);
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    wallet.SetupDescriptorScriptPubKeyMans();
    wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
    wallet.EnsureDDWallet();
    const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "Funding observation");
    BOOST_REQUIRE(destination);
    const auto script = GetScriptForDestination(*destination);
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
    funding.vout.emplace_back(2 * COIN, script);
    funding.vout.emplace_back(0, script);
    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
        TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
    wallet.GetDDWallet()->AddDDUTXO({funding.GetHash(), 1}, 250);
    ProviderMaintenanceRecord preparation;
    preparation.kind = ProviderMaintenanceKind::PREPARE_DGB;
    preparation.maximum_fee = DGBSatoshis{COIN / 10};
    ProviderMaintenanceOutput output;
    output.script_pub_key = script;
    output.dgb_value = DGBSatoshis{3 * COIN};
    preparation.outputs.push_back(output);
    const auto inspect = [&] {
        const auto value = paymaster_app::CapturePreparationFunding(wallet, preparation);
        UniValue encoded{UniValue::VOBJ};
        paymaster_rpc::internal::AddPreparationFunding(encoded, wallet, preparation);
        BOOST_CHECK_EQUAL(encoded.find_value("required_output_satoshis").getInt<int64_t>(), 3 * COIN);
        return std::make_pair(value, encoded);
    };
    const auto known = inspect();
    BOOST_REQUIRE(known.first.confirmed_available_satoshis);
    BOOST_CHECK_EQUAL(*known.first.confirmed_available_satoshis, 2 * COIN);
    BOOST_CHECK_EQUAL(*known.first.capital_shortfall_satoshis, COIN);

    paymaster_app::ProviderReadiness readiness;
    readiness.have_policy = true;
    readiness.have_liquidity_policy = true;
    readiness.liquidity_policy.updated_at = 1000;
    const auto liquidity = [&] {
        return paymaster_rpc::internal::ProviderLiquidityStatusToJSON(readiness, 1000, &wallet).find_value("refill_funding");
    };
    readiness.policy.maximum_network_fee = DGBSatoshis{MIN_PAYMASTER_TX_FEE - 1};
    BOOST_CHECK(liquidity().isNull());
    readiness.policy.maximum_network_fee = DGBSatoshis{MIN_PAYMASTER_TX_FEE};
    BOOST_CHECK_EQUAL(liquidity().find_value("available_dgb_satoshis").getInt<int64_t>(), 2 * COIN);
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    const auto original = faulty.m_records;
    for (const bool unsupported : {false, true}) {
        DataStream key, value;
        key << std::string{"pmpool"};
        if (unsupported) {
            ProviderPoolEntry future;
            future.version = 0xffff;
            value << std::vector<ProviderPoolEntry>{future};
            faulty.m_records[SerializeData{key.begin(), key.end()}] = SerializeData{value.begin(), value.end()};
        } else {
            faulty.unreadable = "pmpool";
        }
        const auto unknown = inspect();
        BOOST_CHECK(!unknown.first.confirmed_available_satoshis);
        BOOST_CHECK(!unknown.first.available_including_unconfirmed_satoshis);
        BOOST_CHECK(!unknown.first.capital_shortfall_satoshis);
        BOOST_CHECK(!unknown.first.funding_shortfall_upper_bound_satoshis);
        BOOST_CHECK(unknown.second.find_value("confirmed_available_satoshis").isNull());
        BOOST_CHECK(liquidity().find_value("available_dgb_satoshis").isNull());
        BOOST_CHECK(liquidity().find_value("shortfall_dgb_satoshis").isNull());
        BOOST_CHECK(liquidity().find_value("available_dd_cents").isNull());
        BOOST_CHECK_EXCEPTION(paymaster_app::GetProviderReadiness(wallet, context, false, false), ApplicationError,
            [&](const ApplicationError& failure) {
                return failure.code.find(unsupported ? "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION" : "PAYMASTER_PROVIDER_OBSERVATION_UNAVAILABLE") == 0;
            });
        faulty.unreadable.clear();
        faulty.m_records = original;
    }
    // Missing safety records establish absence, while a real manual lock
    // establishes a known zero. Neither read-only operation allocates keys.
    BOOST_CHECK_EQUAL(*inspect().first.confirmed_available_satoshis, 2 * COIN);
    BOOST_REQUIRE(wallet.LockCoin({funding.GetHash(), 0}));
    BOOST_CHECK_EQUAL(*inspect().first.confirmed_available_satoshis, 0);
    BOOST_REQUIRE(wallet.UnlockCoin({funding.GetHash(), 0}));
    BOOST_CHECK(faulty.m_records == original);

    DataStream reservation_key, reservation_value;
    reservation_key << std::make_pair(std::string{"pmreserve"}, COutPoint{funding.GetHash(), 0});
    reservation_value << uint16_t{0xffff};
    faulty.m_records[SerializeData{reservation_key.begin(), reservation_key.end()}] = SerializeData{reservation_value.begin(), reservation_value.end()};
    const auto mixed = paymaster_app::CaptureProviderFunding(wallet);
    BOOST_CHECK(!mixed.confirmed_dgb);
    BOOST_REQUIRE(mixed.confirmed_dd);
    BOOST_CHECK_EQUAL(mixed.confirmed_dd->value, 250);
    BOOST_CHECK(liquidity().find_value("shortfall_dgb_satoshis").isNull());
    BOOST_CHECK_EQUAL(liquidity().find_value("available_dd_cents").getInt<int64_t>(), 250);
    faulty.m_records = original;
}

BOOST_AUTO_TEST_CASE(legacy_client_limits_upgrade_without_resetting_usage)
{
    ClientSafetyPolicyV1 legacy;
    ClientFeeLedger ledger;
    ledger.accounting_time_high_water = 200;
    for (const auto state : {BudgetReservationState::RESERVED, BudgetReservationState::SPENT}) {
        ClientFeeReservation reservation;
        reservation.commit_key = state == BudgetReservationState::RESERVED ? uint256S("01") : uint256S("02");
        reservation.service_fee = DDCents{7};
        reservation.state = state;
        reservation.reserved_at = 199;
        reservation.updated_at = 200;
        ledger.reservations.push_back(reservation);
    }
    auto raw_batch = m_wallet.GetDatabase().MakeBatch();
    BOOST_REQUIRE(raw_batch->Write(DBKeys::PAYMASTER_CLIENT_SAFETY, legacy));
    BOOST_REQUIRE(raw_batch->Write(DBKeys::PAYMASTER_CLIENT_FEES, ledger));
    raw_batch.reset();

    const auto before_read = GetMockableDatabase(m_wallet).m_records;
    ClientSafetyPolicy policy;
    BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(m_wallet, policy));
    BOOST_CHECK_EQUAL(policy.version, 1U);
    BOOST_CHECK_EQUAL(policy.maximum_service_fee_per_transaction.value, 100);
    BOOST_CHECK_EQUAL(policy.maximum_service_fee_per_day.value, 1000);
    BOOST_CHECK_EQUAL(policy.maximum_service_fee_bps, -1);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before_read);
    std::string error;
    BOOST_CHECK(CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{100}, error));
    BOOST_CHECK(!CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{101}, error));

    ClientSafetyPolicy reviewed;
    reviewed.maximum_service_fee_per_transaction = DDCents{100};
    reviewed.maximum_service_fee_per_day = DDCents{1000};
    reviewed.maximum_service_fee_bps = 100;
    BOOST_REQUIRE_MESSAGE(SetPaymasterClientSafetyPolicy(m_wallet, reviewed, 150, error), error);
    BOOST_REQUIRE(GetPaymasterClientSafetyPolicy(m_wallet, policy));
    BOOST_CHECK_EQUAL(policy.version, ClientSafetyPolicy::CURRENT_VERSION);
    BOOST_CHECK_EQUAL(policy.maximum_service_fee_bps, 100);
    BOOST_CHECK_EQUAL(policy.updated_at, 200);
    ClientFeeLedger after;
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, after));
    CDataStream expected{SER_DISK, 0}, actual{SER_DISK, 0};
    expected << ledger;
    actual << after;
    BOOST_CHECK(expected.str() == actual.str());
    BOOST_CHECK(CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{1}, error));
    BOOST_CHECK(!CheckPaymasterClientServiceFee(m_wallet, DDCents{100}, DDCents{2}, error));

    // The public RPC/CLI path must also preserve the percentage on omission
    // and retain the exact spent/reserved entries while advancing its clock.
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.wallets.emplace_back(&m_wallet, [](CWallet*) {});
    JSONRPCRequest request;
    request.context = &context;
    request.params = UniValue{UniValue::VARR};
    UniValue limits{UniValue::VOBJ};
    limits.pushKV("maximum_service_fee_per_transaction_cents", 100);
    limits.pushKV("maximum_service_fee_per_day_cents", 1000);
    request.params.push_back(limits);
    const auto saved = setpaymasterclientsafetypolicy().HandleRequest(request);
    BOOST_CHECK_EQUAL(saved.find_value("maximum_service_fee_bps").getInt<int>(), 100);
    request.params.clear();
    const auto status = getpaymasterclientsafetystatus().HandleRequest(request);
    BOOST_CHECK(status.find_value("configured").isTrue());
    BOOST_CHECK_EQUAL(status.find_value("active_reservations").getInt<int>(), 1);
    BOOST_CHECK_EQUAL(status.find_value("reserved_service_fee_cents").getInt<int>(), 7);
    BOOST_CHECK_EQUAL(status.find_value("spent_service_fee_last_day_cents").getInt<int>(), 0);
    // The old spent record is outside the current rolling day; it is retained.
    BOOST_REQUIRE(GetPaymasterClientFeeLedger(m_wallet, after));
    BOOST_REQUIRE_EQUAL(after.reservations.size(), 2U);
    BOOST_CHECK(after.reservations[0].state == BudgetReservationState::RESERVED);
    BOOST_CHECK(after.reservations[1].state == BudgetReservationState::SPENT);
    BOOST_CHECK_EQUAL(after.reservations[1].service_fee.value, 7);
}

BOOST_AUTO_TEST_CASE(client_limits_reject_corrupt_and_unknown_disk_versions)
{
    ClientSafetyPolicy policy;
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_CHECK(batch.ReadPaymasterClientSafetyPolicyWithStatus(policy) == DatabaseReadStatus::NOT_FOUND);
    for (const uint16_t version : {uint16_t{1}, uint16_t{2}, uint16_t{3}, uint16_t{65535}}) {
        auto raw_batch = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(raw_batch->Write(DBKeys::PAYMASTER_CLIENT_SAFETY, version));
        const auto before = GetMockableDatabase(m_wallet).m_records;
        BOOST_CHECK(batch.ReadPaymasterClientSafetyPolicyWithStatus(policy) ==
            (version <= 2 ? DatabaseReadStatus::READ_ERROR : DatabaseReadStatus::UNSUPPORTED_VERSION));
        ClientSafetyPolicy reviewed;
        reviewed.maximum_service_fee_bps = 100;
        std::string error;
        BOOST_CHECK(!SetPaymasterClientSafetyPolicy(m_wallet, reviewed, 201, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_CLIENT_SAFETY_POLICY");
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    }
    ClientSafetyPolicyV1 malformed;
    malformed.maximum_service_fee_per_day = DDCents{1};
    auto raw_batch = m_wallet.GetDatabase().MakeBatch();
    BOOST_REQUIRE(raw_batch->Write(DBKeys::PAYMASTER_CLIENT_SAFETY, malformed));
    BOOST_CHECK(batch.ReadPaymasterClientSafetyPolicyWithStatus(policy) == DatabaseReadStatus::READ_ERROR);
}

BOOST_AUTO_TEST_CASE(restricted_policy_disabled_without_rewriting_saved_state)
{
    const auto height = m_node.chain->getHeight();
    BOOST_REQUIRE(height.has_value());
    const uint256 tip = m_node.chain->getBlockHash(*height);
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(*height, tip);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Restricted legacy test", 100, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 101, error));
    const auto public_hash = GetProviderPolicyHash(policy);
    policy.sponsorship_scope = SponsorshipScope::RESTRICTED;
    BOOST_CHECK(!SetPaymasterProviderPolicy(m_wallet, policy, 102, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED");
    ProviderPolicy saved;
    BOOST_REQUIRE(GetPaymasterProviderPolicy(m_wallet, saved));
    BOOST_CHECK(GetProviderPolicyHash(saved) == public_hash);

    // Simulate a wallet written by the preceding version. Record validation
    // still accepts it, while the new-service boundary refuses it unchanged.
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterPolicy(policy));
    BOOST_REQUIRE(GetPaymasterProviderPolicy(m_wallet, saved));
    BOOST_CHECK(GetProviderPolicyHash(saved) == GetProviderPolicyHash(policy));
    BOOST_CHECK(!SetPaymasterProviderPolicy(m_wallet, saved, 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED");
    BOOST_REQUIRE(batch.ReadPaymasterPolicy(saved));
    BOOST_CHECK(saved.sponsorship_scope == SponsorshipScope::RESTRICTED);
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    const auto readiness = paymaster_rpc::internal::GetProviderReadiness(m_wallet, context, false, false);
    BOOST_CHECK(!readiness.ready);
    BOOST_CHECK_EQUAL(readiness.available_funding_models, 0);
    BOOST_CHECK(std::find(readiness.errors.begin(), readiness.errors.end(),
                          "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED") != readiness.errors.end());
    RestrictedServiceDescriptor descriptor;
    BOOST_CHECK(!BuildRestrictedServiceDescriptor(m_wallet, identity, saved, {}, {}, {}, "Legacy", {}, {}, 103, 120, descriptor, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_RESTRICTED_SPONSORSHIP_DISABLED");
}

BOOST_AUTO_TEST_CASE(refill_suggestions_preserve_saved_limits_and_separate_payment_budgets)
{
    using namespace paymaster_rpc::internal;
    ProviderReadiness readiness;
    readiness.have_policy = true;
    readiness.policy.funding_models = FUNDING_MODEL_USER_PAID;
    readiness.have_safety_policy = true;
    auto& payment_limits = readiness.safety_policy.user_paid;
    payment_limits.maximum_network_fee_per_transaction = DGBSatoshis{10000000};
    payment_limits.maximum_network_fee_per_hour = DGBSatoshis{100000000};
    payment_limits.maximum_network_fee_per_day = DGBSatoshis{1000000000};
    const auto check_proposal = [&](int64_t fee) {
        const auto status = ProviderLiquidityStatusToJSON(readiness, 100);
        BOOST_CHECK(status.find_value("policy_configured").isFalse());
        const auto& policy = status.find_value("policy");
        BOOST_CHECK(policy.find_value("paid_maintenance_approved").isFalse());
        BOOST_CHECK_EQUAL(policy.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>(), fee);
        BOOST_CHECK_EQUAL(policy.find_value("maximum_maintenance_fee_per_hour_satoshis").getInt<int64_t>(), 4 * fee);
        BOOST_CHECK_EQUAL(policy.find_value("maximum_maintenance_fee_per_day_satoshis").getInt<int64_t>(), 20 * fee);
        return policy;
    };
    auto proposal = check_proposal(50000000);
    BOOST_CHECK_EQUAL(proposal.find_value("target_admission_carriers").getInt<int>(), 3);
    BOOST_CHECK_EQUAL(proposal.find_value("target_operational_carriers").getInt<int>(), 1);
    payment_limits.maximum_network_fee_per_transaction = DGBSatoshis{1};
    check_proposal(50000000); // A customer-budget edit must not change refill proposals.
    for (int i = 0; i < 9; ++i) {
        ProviderPoolEntry entry;
        entry.purpose = PoolPurpose::ADMISSION;
        entry.asset = PoolAsset::DGB;
        entry.state = PoolEntryState::AVAILABLE;
        readiness.pool_entries.push_back(entry);
    }
    check_proposal(200000000); // Extra admission outputs also increase transaction size.
    readiness.pool_entries.clear();
    readiness.policy.funding_models = FUNDING_MODEL_SPONSORED;
    proposal = check_proposal(50000000);
    BOOST_CHECK_EQUAL(proposal.find_value("target_admission_carriers").getInt<int>(), 0);
    BOOST_CHECK_EQUAL(proposal.find_value("target_operational_carriers").getInt<int>(), 0);

    readiness.have_liquidity_policy = true;
    readiness.liquidity_policy.automatic_replenishment = false;
    readiness.liquidity_policy.paid_maintenance_approved = true;
    readiness.liquidity_policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{12345678};
    readiness.liquidity_policy.maximum_maintenance_fee_per_hour = DGBSatoshis{23456789};
    readiness.liquidity_policy.maximum_maintenance_fee_per_day = DGBSatoshis{34567890};
    const auto status = ProviderLiquidityStatusToJSON(readiness, 101);
    BOOST_CHECK(status.find_value("policy_configured").isTrue());
    const auto& saved = status.find_value("policy");
    BOOST_CHECK(saved.find_value("automatic_replenishment").isFalse());
    BOOST_CHECK(saved.find_value("paid_maintenance_approved").isTrue());
    BOOST_CHECK_EQUAL(saved.find_value("maximum_maintenance_fee_per_transaction_satoshis").getInt<int64_t>(), 12345678);
    BOOST_CHECK_EQUAL(saved.find_value("maximum_maintenance_fee_per_hour_satoshis").getInt<int64_t>(), 23456789);
    BOOST_CHECK_EQUAL(saved.find_value("maximum_maintenance_fee_per_day_satoshis").getInt<int64_t>(), 34567890);
}

BOOST_AUTO_TEST_CASE(provider_activity_ignores_completed_and_expired_authority)
{
    paymaster_app::ProviderReadiness readiness;
    for (const auto state : {BudgetReservationState::RESERVED, BudgetReservationState::SPENT, BudgetReservationState::RELEASED}) {
        ProviderBudgetReservation reservation;
        reservation.state = state;
        readiness.budget_ledger.reservations.push_back(reservation);
    }
    for (const auto state : {CapacityAdmissionState::RESERVED, CapacityAdmissionState::PROMOTED, CapacityAdmissionState::RELEASED}) {
        ProviderCapacityAdmission admission;
        admission.state = state;
        admission.expires_at = 101;
        readiness.budget_ledger.capacity_admissions.push_back(admission);
    }
    auto expired = readiness.budget_ledger.capacity_admissions.front();
    expired.expires_at = 100;
    readiness.budget_ledger.capacity_admissions.push_back(expired);
    for (const auto state : {PoolEntryState::RESERVED, PoolEntryState::COMMITTED, PoolEntryState::SPENT,
                             PoolEntryState::RELEASED, PoolEntryState::PENDING_SUCCESSOR, PoolEntryState::AVAILABLE}) {
        ProviderPoolEntry entry;
        entry.state = state;
        entry.purpose = PoolPurpose::OPERATIONAL;
        readiness.pool_entries.push_back(entry);
    }
    auto confirmed = readiness.pool_entries.back();
    confirmed.confirmation_height = 1;
    readiness.pool_entries.push_back(confirmed);
    auto admission_output = readiness.pool_entries.front();
    admission_output.purpose = PoolPurpose::ADMISSION;
    readiness.pool_entries.push_back(admission_output);
    auto activity = paymaster_app::CaptureProviderActivity(readiness, 100);
    BOOST_CHECK_EQUAL(activity.active_payments, 1);
    BOOST_CHECK_EQUAL(activity.capacity_requests, 1);
    BOOST_CHECK_EQUAL(activity.reserved_outputs, 1);
    BOOST_CHECK_EQUAL(activity.pending_confirmations, 2);
    readiness.budget_ledger.reservations.front().state = BudgetReservationState::SPENT;
    readiness.pool_entries.front().state = PoolEntryState::COMMITTED;
    readiness.pool_entries[4].state = PoolEntryState::AVAILABLE;
    readiness.pool_entries[4].confirmation_height = 1;
    readiness.pool_entries[5].confirmation_height = 1;
    activity = paymaster_app::CaptureProviderActivity(readiness, 101);
    BOOST_CHECK_EQUAL(activity.active_payments, 0U);
    BOOST_CHECK_EQUAL(activity.capacity_requests, 0U);
    BOOST_CHECK_EQUAL(activity.reserved_outputs, 0U);
    BOOST_CHECK_EQUAL(activity.pending_confirmations, 0U);
}

BOOST_AUTO_TEST_CASE(provider_refill_distinguishes_confirmed_reservations_from_pending_replacements)
{
    using namespace paymaster_app;
    for (const auto asset : {PoolAsset::DGB, PoolAsset::DD_CARRIER}) {
        ProviderPoolEntry reserved;
        reserved.purpose = PoolPurpose::OPERATIONAL;
        reserved.asset = asset;
        reserved.state = PoolEntryState::RESERVED;
        reserved.confirmation_height = 1;
        if (asset == PoolAsset::DGB) reserved.dgb_value = DGBSatoshis{MIN_PAYMASTER_TX_FEE};
        else reserved.carrier_value = DDCents{100};
        const auto count = [&](const std::vector<ProviderPoolEntry>& entries) {
            return CountLiquiditySlots(entries, PoolPurpose::OPERATIONAL, asset, 2);
        };
        auto counts = count({reserved});
        BOOST_CHECK_EQUAL(counts.target_counted, 1U);
        BOOST_CHECK_EQUAL(counts.ready, 0U);
        BOOST_CHECK_EQUAL(counts.pending, 0U);
        BOOST_CHECK_EQUAL(counts.missing, 1U);

        auto replacement = reserved;
        replacement.state = PoolEntryState::PENDING_SUCCESSOR;
        replacement.confirmation_height = 0;
        counts = count({reserved, replacement});
        BOOST_CHECK_EQUAL(counts.ready, 0U);
        BOOST_CHECK_EQUAL(counts.pending, 1U);
        BOOST_CHECK_EQUAL(counts.missing, 0U);
        replacement.state = PoolEntryState::AVAILABLE;
        BOOST_CHECK_EQUAL(count({reserved, replacement}).pending, 1U);
        replacement.confirmation_height = 2;
        counts = count({reserved, replacement});
        BOOST_CHECK_EQUAL(counts.ready, 1U);
        BOOST_CHECK_EQUAL(counts.pending, 0U);
        BOOST_CHECK_EQUAL(counts.missing, 0U);
        reserved.confirmation_height = 0;
        BOOST_CHECK_EQUAL(count({reserved, replacement}).pending, 1U);
    }
}

BOOST_AUTO_TEST_CASE(provider_automation_capacity_pause_preserves_approval)
{
    using namespace paymaster_app;
    CWallet provider_wallet{m_node.chain.get(), "Automation status", CreateMockableWalletDatabase()};
    BOOST_REQUIRE(provider_wallet.LoadWallet() == DBErrors::LOAD_OK);
    Manager manager{true};
    WalletContext context;
    context.paymaster = &manager;
    ProviderReadiness readiness;
    readiness.have_identity = true;
    readiness.identity.provider_id = uint256::ONE;
    readiness.have_policy = true;
    // A fee cap below the Paymaster minimum leaves no usable operational slot.
    readiness.policy.maximum_network_fee = DGBSatoshis{MIN_PAYMASTER_TX_FEE};
    // The service status is reported only for read, enabled settings.
    readiness.have_settings = true;
    readiness.settings.enabled = true;
    readiness.have_liquidity_policy = true;
    auto& policy = readiness.liquidity_policy;
    policy.target_admission_dgb = 1;
    policy.paid_maintenance_approved = true;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{1000};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{5000};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{10000};
    ProviderPoolEntry entry;
    entry.dgb_value = DGBSatoshis{1000};
    entry.confirmation_height = 1;
    readiness.pool_entries.push_back(entry);
    entry.purpose = PoolPurpose::OPERATIONAL;
    entry.state = PoolEntryState::RESERVED;
    // Only a slot that meets the operational minimum counts toward the target.
    entry.dgb_value = DGBSatoshis{MinimumProviderOperationalDGBValue(readiness.policy.maximum_network_fee)};
    readiness.pool_entries.push_back(entry);
    readiness.errors = {"PAYMASTER_OPERATIONAL_SLOT_MISSING"};
    BOOST_REQUIRE(manager.StartProvider(provider_wallet.GetName(), readiness.identity.provider_id));
    manager.SetProviderServiceStatus(provider_wallet.GetName(), ProviderServiceState::WAITING_FOR_LIQUIDITY_CONFIRMATION,
                                    "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING");
    const auto database_before = provider_wallet.GetDatabase().nUpdateCounter.load();
    auto status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100);
    BOOST_CHECK(status.enabled);
    BOOST_CHECK(status.paid_maintenance_approved);
    BOOST_CHECK(status.state == ProviderAutomationState::PAUSED);
    BOOST_CHECK_EQUAL(status.reason, "PAYMASTER_PAYMENT_CAPACITY_IN_USE");
    // The captured observation time, not another wall-clock sample, controls
    // an admitted request exactly at expiry. These reads mutate no authority.
    {
        ScopedPaymasterMockTime later_clock{1000};
        readiness.pool_entries.back().state = PoolEntryState::AVAILABLE;
        ProviderCapacityAdmission admission;
        admission.state = CapacityAdmissionState::RESERVED;
        admission.expires_at = 101;
        readiness.budget_ledger.capacity_admissions.push_back(admission);
        status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100);
        BOOST_CHECK(status.state == ProviderAutomationState::PAUSED);
        BOOST_CHECK_EQUAL(status.reason, "PAYMASTER_PAYMENT_CAPACITY_IN_USE");
        status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 101);
        BOOST_CHECK(status.state == ProviderAutomationState::BLOCKED);
        BOOST_CHECK_EQUAL(status.reason, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
        readiness.budget_ledger.capacity_admissions.clear();
        readiness.pool_entries.back().state = PoolEntryState::RESERVED;
    }
    // Real missing capital must not be mistaken for temporarily reserved capacity.
    readiness.pool_entries.front().state = PoolEntryState::SPENT;
    status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100);
    BOOST_CHECK(status.state == ProviderAutomationState::BLOCKED);
    BOOST_CHECK_EQUAL(status.reason, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
    readiness.pool_entries.front().state = PoolEntryState::AVAILABLE;
    readiness.pool_entries.back().state = PoolEntryState::PENDING_SUCCESSOR;
    status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100);
    BOOST_CHECK(status.state == ProviderAutomationState::WAITING_CONFIRMATION);
    readiness.pool_entries.back().state = PoolEntryState::AVAILABLE;
    readiness.errors.clear();
    readiness.ready = true;
    status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100);
    BOOST_CHECK(status.state == ProviderAutomationState::READY);
    BOOST_CHECK(status.reason.empty());
    for (const auto* reason : {"", "PAYMASTER_SAFETY_LIMIT_EXHAUSTED"}) {
        manager.SetProviderServiceStatus(provider_wallet.GetName(), ProviderServiceState::DRAIN_ONLY, reason);
        status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100, true);
        BOOST_CHECK(status.state == ProviderAutomationState::PAUSED);
        BOOST_CHECK_EQUAL(status.reason,
                          *reason ? reason : "PAYMASTER_PROVIDER_DRAIN_ONLY");
        BOOST_CHECK(status.enabled);
        BOOST_CHECK(status.paid_maintenance_approved);
        BOOST_CHECK(manager.GetProviderServiceStatus(provider_wallet.GetName()).state == ProviderServiceState::DRAIN_ONLY);
    }
    manager.SetProviderServiceStatus(provider_wallet.GetName(), ProviderServiceState::FAULT);
    status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100);
    BOOST_CHECK(status.state == ProviderAutomationState::BLOCKED);
    BOOST_CHECK_EQUAL(status.reason, "PAYMASTER_AUTOMATIC_SERVICE_ERROR");
    manager.SetProviderServiceStatus(provider_wallet.GetName(), ProviderServiceState::WAITING_FOR_READINESS,
                                    "PAYMASTER_PROVIDER_SYNCING");
    status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100, false);
    BOOST_CHECK(status.state == ProviderAutomationState::PAUSED);
    BOOST_CHECK_EQUAL(status.reason, "PAYMASTER_PROVIDER_SYNCING");
    status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100, true);
    BOOST_CHECK(status.state == ProviderAutomationState::READY);
    BOOST_CHECK(status.reason.empty());
    // Observing a recovered wait must not change the worker or wallet policy.
    const auto worker = manager.GetProviderServiceStatus(provider_wallet.GetName());
    BOOST_CHECK(worker.state == ProviderServiceState::WAITING_FOR_READINESS);
    BOOST_CHECK_EQUAL(worker.last_error, "PAYMASTER_PROVIDER_SYNCING");
    manager.SetProviderServiceStatus(provider_wallet.GetName(), ProviderServiceState::FAULT,
                                    "PAYMASTER_PROVIDER_SYNCING");
    status = CaptureProviderAutomationStatus(provider_wallet, context, readiness, 100, true);
    BOOST_CHECK(status.state == ProviderAutomationState::BLOCKED);
    BOOST_CHECK_EQUAL(provider_wallet.GetDatabase().nUpdateCounter.load(), database_before);
    BOOST_CHECK(policy.automatic_replenishment && policy.paid_maintenance_approved);
}

BOOST_AUTO_TEST_CASE(provider_start_wait_reports_only_current_worker_gate)
{
    using namespace paymaster_app;
    CWallet wallet{m_node.chain.get(), "Pending provider", CreateMockableWalletDatabase()};
    BOOST_REQUIRE(wallet.LoadWallet() == DBErrors::LOAD_OK);
    Manager manager{true};
    WalletContext context;
    context.paymaster = &manager;
    ProviderReadiness readiness;
    readiness.have_identity = readiness.have_settings = true;
    readiness.identity.provider_id = uint256::ONE;
    readiness.settings.enabled = readiness.settings.autostart = true;
    const std::string gate{"PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED"};
    readiness.errors = {"PAYMASTER_OPERATIONAL_SLOT_MISSING", gate};
    manager.SetProviderServiceStatus(wallet.GetName(), ProviderServiceState::WAITING_FOR_READINESS, gate);
    const auto observe = [&] { return CaptureProviderLifecycleStatus(wallet, context, readiness, true); };
    const auto pending = observe();
    BOOST_CHECK(!pending.running);
    BOOST_CHECK(pending.service.state == ProviderServiceState::WAITING_FOR_READINESS);
    BOOST_CHECK_EQUAL(pending.service.last_error, gate);

    readiness.errors.pop_back();
    BOOST_CHECK(observe().service.last_error.empty());
    readiness.errors.push_back(gate);
    readiness.settings.autostart = false;
    const auto stopped = observe();
    BOOST_CHECK(stopped.service.state == ProviderServiceState::STOPPED);
    BOOST_CHECK(stopped.service.last_error.empty());
    readiness.settings.enabled = false;
    readiness.settings.autostart = true;
    BOOST_CHECK(observe().service.last_error.empty());
    BOOST_CHECK_EQUAL(manager.GetProviderServiceStatus(wallet.GetName()).last_error, gate);
}

BOOST_AUTO_TEST_CASE(provider_sync_observation_preserves_unresolved_gates)
{
    using namespace paymaster_rpc::internal;
    for (const auto state : {ProviderServiceState::WAITING_FOR_READINESS, ProviderServiceState::FAULT,
                            ProviderServiceState::DRAIN_ONLY, ProviderServiceState::WAITING_FOR_UNLOCK}) {
        for (const auto* error : {"PAYMASTER_PROVIDER_SYNCING", "PAYMASTER_SUBMIT_BINDING_MISMATCH", "PAYMASTER_FUTURE_ERROR"}) {
            const ProviderServiceStatus worker{state, error};
            for (const bool ready : {false, true}) {
                for (const bool synchronized : {false, true}) {
                    const auto observation = ProviderServiceStatusForObservation(worker, ready, synchronized);
                    const bool recovered = ready && synchronized && state == ProviderServiceState::WAITING_FOR_READINESS &&
                        worker.last_error == "PAYMASTER_PROVIDER_SYNCING";
                    BOOST_CHECK(observation.state == (recovered ? ProviderServiceState::ACTIVE : state));
                    BOOST_CHECK_EQUAL(observation.last_error, recovered ? "" : error);
                }
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(provider_refill_admission_requires_current_payment_readiness)
{
    using namespace paymaster_rpc::internal;
    ProviderReadiness readiness;
    readiness.ready = readiness.pool_ready = true;
    readiness.pool.complete_operational_slots = 2; // Target three, but two complete slots can serve.
    const std::vector<ProviderServiceStatus> refill_waits{
        {ProviderServiceState::REPLENISHING_LIQUIDITY, "PAYMASTER_POOL_WAITING_DGB"},
        {ProviderServiceState::REPLENISHING_LIQUIDITY, "PAYMASTER_POOL_WAITING_FUNDS"},
        {ProviderServiceState::REPLENISHING_LIQUIDITY, "PAYMASTER_MAINTENANCE_FEE_EXCEEDED"},
        {ProviderServiceState::WAITING_FOR_MAINTENANCE_APPROVAL, "PAYMASTER_MAINTENANCE_APPROVAL_REQUIRED"},
        {ProviderServiceState::WAITING_FOR_MAINTENANCE_APPROVAL, "PAYMASTER_MAINTENANCE_LIMIT_EXHAUSTED"},
        {ProviderServiceState::WAITING_FOR_LIQUIDITY_CONFIRMATION, "PAYMASTER_LIQUIDITY_CONFIRMATION_PENDING"},
        {ProviderServiceState::WAITING_FOR_READINESS, "PAYMASTER_AUTOMATIC_REPLENISHMENT_DISABLED"},
    };
    for (const auto& status : refill_waits) {
        BOOST_CHECK(ProviderCanServeDuringRefill(status, readiness, true));
        BOOST_CHECK(!ProviderCanServeDuringRefill(status, readiness, false));
        auto blocked = readiness;
        blocked.ready = false;
        BOOST_CHECK(!ProviderCanServeDuringRefill(status, blocked, true));
        blocked = readiness;
        blocked.pool_ready = false;
        BOOST_CHECK(!ProviderCanServeDuringRefill(status, blocked, true));
        blocked = readiness;
        blocked.pool.complete_operational_slots = 0;
        BOOST_CHECK(!ProviderCanServeDuringRefill(status, blocked, true));
        // Even an inconsistent snapshot with ready=true cannot hide a gate.
        for (const auto* error : {"PAYMASTER_WALLET_LOCKED", "PAYMASTER_PROVIDER_SYNCING",
                                 "PAYMASTER_ADMISSION_DGB_MISSING", "PAYMASTER_OPERATIONAL_SLOT_MISSING",
                                 "PAYMASTER_SAFETY_LIMIT_EXHAUSTED", "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED",
                                 "PAYMASTER_INVALID_MAINTENANCE_LEDGER", "PAYMASTER_FUTURE_ERROR"}) {
            blocked = readiness;
            blocked.errors = {error};
            BOOST_CHECK(!ProviderCanServeDuringRefill(status, blocked, true));
        }
        for (const auto state : {ProviderServiceState::FAULT, ProviderServiceState::DRAIN_ONLY,
                                ProviderServiceState::WAITING_FOR_UNLOCK, ProviderServiceState::STOPPED}) {
            BOOST_CHECK(!ProviderCanServeDuringRefill({state, status.last_error}, readiness, true));
        }
        for (const auto* error : {"", "PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE",
                                 "PAYMASTER_POOL_PREPARATION_PENDING", "PAYMASTER_MAINTENANCE_FEE_CHANGED",
                                 "PAYMASTER_LIQUIDITY_REPLENISHMENT_FAILED", "PAYMASTER_DATABASE_WRITE",
                                 "PAYMASTER_SUBMIT_BINDING_MISMATCH", "PAYMASTER_FUTURE_ERROR"}) {
            BOOST_CHECK(!ProviderCanServeDuringRefill({status.state, error}, readiness, true));
        }
    }
    readiness.available_funding_models = FUNDING_MODEL_SPONSORED;
    BOOST_CHECK(ProviderCanServeDuringRefill({ProviderServiceState::WAITING_FOR_READINESS,
        "PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE"}, readiness, true));
    readiness.available_funding_models = FUNDING_MODEL_USER_PAID;
    BOOST_CHECK(!ProviderCanServeDuringRefill({ProviderServiceState::WAITING_FOR_READINESS,
        "PAYMASTER_LIQUIDITY_TARGETS_INCOMPLETE"}, readiness, true));
}

BOOST_AUTO_TEST_CASE(paymaster_dd_reservations_are_owned_but_not_spendable)
{
    m_wallet.EnsureDDWallet();
    DigiDollarWallet* const dd_wallet = m_wallet.GetDDWallet();
    BOOST_REQUIRE(dd_wallet != nullptr);

    const COutPoint ordinary{uint256::ONE, 0};
    const COutPoint provider_carrier{uint256S("02"), 0};
    const COutPoint client_input{uint256S("03"), 0};
    dd_wallet->AddDDUTXO(ordinary, 9000);
    dd_wallet->AddDDUTXO(provider_carrier, 400);
    dd_wallet->AddDDUTXO(client_input, 600);

    ProviderPoolEntry carrier_entry;
    carrier_entry.outpoint = provider_carrier;
    carrier_entry.purpose = PoolPurpose::OPERATIONAL;
    carrier_entry.asset = PoolAsset::DD_CARRIER;
    carrier_entry.state = PoolEntryState::AVAILABLE;
    carrier_entry.carrier_value = DDCents{400};
    CKey carrier_key;
    carrier_key.MakeNewKey(true);
    TaprootBuilder carrier_builder;
    carrier_builder.Finalize(XOnlyPubKey{carrier_key.GetPubKey()});
    carrier_entry.script_pub_key =
        GetScriptForDestination(carrier_builder.GetOutput());
    carrier_entry.confirmation_height = 1;
    carrier_entry.updated_at = 1;

    InputReservation client_reservation;
    client_reservation.outpoint = client_input;
    client_reservation.request_id = "550e8400-e29b-41d4-a716-446655440099";
    client_reservation.session_id = uint256S("04");
    client_reservation.role = ReservationRole::USER_DD;
    client_reservation.created_at = 1;

    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({carrier_entry}));
    BOOST_REQUIRE(batch.WritePaymasterReservation(client_reservation));

    const DigiDollarBalanceSummary reserved = dd_wallet->GetDDBalanceSummary();
    BOOST_CHECK_EQUAL(reserved.confirmed_total, 10000);
    BOOST_CHECK_EQUAL(reserved.spendable, 9000);
    BOOST_CHECK_EQUAL(reserved.paymaster_reserved, 1000);
    BOOST_CHECK_EQUAL(dd_wallet->GetTotalDDBalance(), 10000);
    BOOST_CHECK_EQUAL(dd_wallet->GetSpendableDDBalance().value(), 9000);

    const std::vector<DDUtxo> selectable = dd_wallet->GetDDUTXOs();
    BOOST_REQUIRE_EQUAL(selectable.size(), 1U);
    BOOST_CHECK(selectable.front().outpoint == ordinary);

    // Once both durable locks are gone, the exact same wallet-owned outputs
    // become ordinary spendable balance again.
    BOOST_REQUIRE(batch.ErasePaymasterReservation(client_input));
    carrier_entry.state = PoolEntryState::SPENT;
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({carrier_entry}));
    const DigiDollarBalanceSummary released = dd_wallet->GetDDBalanceSummary();
    BOOST_CHECK_EQUAL(released.confirmed_total, 10000);
    BOOST_CHECK_EQUAL(released.spendable, 10000);
    BOOST_CHECK_EQUAL(released.paymaster_reserved, 0);
}

BOOST_AUTO_TEST_CASE(unreadable_paymaster_locks_fail_closed_for_coin_selection)
{
    const COutPoint reserved_input{uint256S("05"), 0};
    InputReservation reservation;
    reservation.version = 0;
    reservation.outpoint = reserved_input;
    reservation.request_id = "550e8400-e29b-41d4-a716-446655440098";
    reservation.session_id = uint256S("06");
    reservation.created_at = 1;
    {
        auto batch = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(batch->Write(
            std::make_pair(DBKeys::PAYMASTER_RESERVATION, reserved_input),
            reservation));
    }
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, reserved_input));

    ProviderPoolEntry outdated_pool_entry;
    outdated_pool_entry.version = 1;
    outdated_pool_entry.outpoint = COutPoint{uint256S("07"), 0};
    outdated_pool_entry.state = PoolEntryState::AVAILABLE;
    {
        auto batch = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(batch->Write(
            DBKeys::PAYMASTER_PROVIDER_POOL,
            std::vector<ProviderPoolEntry>{outdated_pool_entry}));
    }
    std::set<COutPoint> pool_inputs;
    BOOST_CHECK(GetPaymasterProviderPoolInputs(m_wallet, pool_inputs) ==
                DatabaseReadStatus::UNSUPPORTED_VERSION);
    BOOST_CHECK(pool_inputs.empty());
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet,
                                         outdated_pool_entry.outpoint));

    m_wallet.EnsureDDWallet();
    auto* const dd_wallet = m_wallet.GetDDWallet();
    BOOST_REQUIRE(dd_wallet);
    dd_wallet->AddDDUTXO(COutPoint{uint256S("08"), 0}, 9000);
    const auto unavailable = dd_wallet->GetDDBalanceSummary();
    BOOST_CHECK(!unavailable.availability_known);
    BOOST_CHECK(!dd_wallet->GetSpendableDDBalance());
    BOOST_CHECK(!dd_wallet->GetPaymasterReservedDDBalance());
    std::vector<COutPoint> selected;
    CAmount selected_total{0};
    std::string selection_error;
    BOOST_CHECK(!dd_wallet->SelectAllSpendableDDCoins(9000, selected, selected_total, nullptr, selection_error));
    BOOST_CHECK_EQUAL(selection_error, "DigiDollar spendable balance unavailable");
    BOOST_CHECK(selected.empty());
    BOOST_CHECK_EQUAL(selected_total, 0);
    CKey recipient_key;
    recipient_key.MakeNewKey(true);
    const CDigiDollarAddress recipient{EncodeDigiDollarAddress(WitnessV1Taproot{XOnlyPubKey{recipient_key.GetPubKey()}})};
    DDTransferPlan plan;
    BOOST_CHECK(!dd_wallet->PlanDigiDollarTransfer({{recipient, 100}}, plan, selection_error));
    BOOST_CHECK(plan.error_code == DDTransferPlanError::DD_AVAILABILITY_UNKNOWN);
    BOOST_CHECK_EQUAL(unavailable.confirmed_total, 9000);
    BOOST_CHECK_EQUAL(unavailable.spendable, 0);
    BOOST_CHECK_EQUAL(unavailable.paymaster_reserved, 0);
    // The output list reports the same gap instead of looking complete.
    bool listed_known{true};
    BOOST_CHECK(dd_wallet->GetDDUTXOs(/*include_unconfirmed=*/false, &listed_known).empty());
    BOOST_CHECK(!listed_known);
    BOOST_CHECK_THROW(dd_wallet->GetDDUTXOs(), std::runtime_error);
    {
        LOCK(m_wallet.cs_wallet);
        PaymasterInputReservations reservations{&m_wallet};
        BOOST_CHECK(reservations.GetReservationStatus(outdated_pool_entry.outpoint) ==
                    DatabaseReadStatus::UNSUPPORTED_VERSION);
        const auto corrupt_rows = GetMockableDatabase(m_wallet).m_records;
        BOOST_CHECK(!WalletBatch{m_wallet.GetDatabase()}.WritePaymasterProviderPool({}));
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == corrupt_rows);
        // Repair only the intentionally corrupt fixture row through the raw
        // test database. Production writes may not discard unreadable history.
        BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Erase(DBKeys::PAYMASTER_PROVIDER_POOL));
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterProviderPool({}));
    }
    const auto available = dd_wallet->GetDDBalanceSummary();
    BOOST_CHECK(available.availability_known);
    BOOST_CHECK_EQUAL(available.confirmed_total, 9000);
    BOOST_CHECK_EQUAL(available.spendable, 9000);
    BOOST_CHECK_EQUAL(dd_wallet->GetDDUTXOs(/*include_unconfirmed=*/false, &listed_known).size(), 1U);
    BOOST_CHECK(listed_known);
}

BOOST_AUTO_TEST_CASE(paymaster_input_scan_reuses_pool_without_cross_scan_cache)
{
    auto database = std::make_unique<CountingPaymasterDatabase>();
    auto& counted = *database;
    CWallet wallet{m_node.chain.get(), "paymaster-input-scan", std::move(database)};
    LOCK(wallet.cs_wallet);
    CKey key;
    key.MakeNewKey(true);
    TaprootBuilder builder;
    builder.Finalize(XOnlyPubKey{key.GetPubKey()});
    const auto script = GetScriptForDestination(builder.GetOutput());
    std::vector<ProviderPoolEntry> pool;
    for (uint32_t i = 0; i < 256; ++i) {
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{uint256::ONE, i};
        entry.purpose = PoolPurpose::OPERATIONAL;
        entry.asset = PoolAsset::DD_CARRIER;
        entry.state = PoolEntryState::AVAILABLE;
        entry.carrier_value = DDCents{100};
        entry.script_pub_key = script;
        entry.confirmation_height = 1;
        entry.updated_at = 1;
        pool.push_back(entry);
    }
    WalletBatch batch{wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
    InputReservation reservation;
    reservation.outpoint = COutPoint{uint256::ONE, 300};
    reservation.request_id = "550e8400-e29b-41d4-a716-446655440097";
    reservation.session_id = uint256S("02");
    reservation.role = ReservationRole::USER_DD;
    reservation.created_at = 1;
    BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));

    // Deterministic I/O regression; elapsed times are diagnostic, not flaky
    // machine-dependent acceptance thresholds.
    std::vector<bool> before;
    counted.batches = 0;
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < 512; ++i) {
        before.push_back(IsPaymasterInputReserved(wallet, COutPoint{uint256::ONE, i}));
    }
    const auto baseline = std::chrono::steady_clock::now() - start;
    BOOST_CHECK_EQUAL(counted.batches, 512U);
    counted.batches = 0;
    const auto scan_start = std::chrono::steady_clock::now();
    {
        PaymasterInputReservations scan{&wallet};
        for (uint32_t i = 0; i < 512; ++i) {
            BOOST_CHECK_EQUAL(scan.IsReserved(COutPoint{uint256::ONE, i}), before[i]);
        }
    }
    const auto optimized = std::chrono::steady_clock::now() - scan_start;
    BOOST_CHECK_EQUAL(counted.batches, 1U);
    BOOST_TEST_MESSAGE("Paymaster 512-input/256-pool scan: individual="
        << std::chrono::duration_cast<std::chrono::microseconds>(baseline).count()
        << "us, batched=" << std::chrono::duration_cast<std::chrono::microseconds>(optimized).count()
        << "us; database batches 512 -> 1");

    // Production balance/selection hooks use that same bounded view.
    wallet.EnsureDDWallet();
    auto* dd_wallet = wallet.GetDDWallet();
    BOOST_REQUIRE(dd_wallet);
    dd_wallet->AddDDUTXO(COutPoint{uint256::ONE, 0}, 100);
    dd_wallet->AddDDUTXO(reservation.outpoint, 100);
    dd_wallet->AddDDUTXO(COutPoint{uint256::ONE, 511}, 100);
    counted.batches = 0;
    const auto balance = dd_wallet->GetDDBalanceSummary();
    BOOST_CHECK_EQUAL(balance.confirmed_total, 300);
    BOOST_CHECK_EQUAL(balance.paymaster_reserved, 200);
    BOOST_CHECK_EQUAL(balance.spendable, 100);
    BOOST_CHECK_EQUAL(counted.batches, 1U);
    counted.batches = 0;
    BOOST_CHECK_EQUAL(dd_wallet->GetDDUTXOs().size(), 1U);
    BOOST_CHECK_EQUAL(counted.batches, 1U);

    // New scans immediately see releases and transaction rollback.
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({}));
    BOOST_REQUIRE(batch.ErasePaymasterReservation(reservation.outpoint));
    {
        PaymasterInputReservations scan{&wallet};
        BOOST_CHECK(!scan.IsReserved(pool.front().outpoint));
        BOOST_CHECK(!scan.IsReserved(reservation.outpoint));
    }
    BOOST_REQUIRE(batch.TxnBegin());
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
    {
        PaymasterInputReservations scan{&wallet};
        BOOST_CHECK(scan.IsReserved(pool.front().outpoint));
    }
    BOOST_REQUIRE(batch.TxnAbort());
    {
        PaymasterInputReservations scan{&wallet};
        BOOST_CHECK(!scan.IsReserved(pool.front().outpoint));
    }

    // Unreadable and unsupported records stay protected, even on a later
    // point lookup in the same scan. A new successful scan is not poisoned.
    counted.m_pass = false;
    {
        PaymasterInputReservations scan{&wallet};
        BOOST_CHECK(scan.IsReserved(COutPoint{uint256::ONE, 511}));
    }
    counted.m_pass = true;
    pool.front().version = 0;
    BOOST_REQUIRE(wallet.GetDatabase().MakeBatch()->Write(DBKeys::PAYMASTER_PROVIDER_POOL, pool));
    {
        PaymasterInputReservations scan{&wallet};
        BOOST_CHECK(scan.IsReserved(COutPoint{uint256::ONE, 511}));
        BOOST_CHECK(scan.IsReserved(pool.back().outpoint));
    }
    BOOST_CHECK(!batch.WritePaymasterProviderPool({}));
    BOOST_REQUIRE(wallet.GetDatabase().MakeBatch()->Erase(DBKeys::PAYMASTER_PROVIDER_POOL));
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({}));
    reservation.version = 0;
    BOOST_REQUIRE(wallet.GetDatabase().MakeBatch()->Write(
        std::make_pair(DBKeys::PAYMASTER_RESERVATION, reservation.outpoint), reservation));
    {
        PaymasterInputReservations scan{&wallet};
        BOOST_CHECK(scan.IsReserved(reservation.outpoint));
        BOOST_CHECK(!scan.IsReserved(COutPoint{uint256::ONE, 511}));
    }
}

BOOST_AUTO_TEST_CASE(pool_history_queries_follow_protected_sources_not_wallet_size)
{
    auto owned = std::make_unique<UnreadablePaymasterDatabase>();
    auto& database = *owned;
    CWallet wallet{m_node.chain.get(), "historical-input-scan", std::move(owned)};
    LOCK(wallet.cs_wallet);
    CKey key;
    key.MakeNewKey(true);
    const auto script = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    COutPoint historical;
    for (uint32_t i = 0; i < 1000; ++i) {
        CMutableTransaction tx;
        tx.nLockTime = i;
        tx.vin.emplace_back(COutPoint{uint256::ONE, i});
        tx.vout.emplace_back(10000000, script);
        tx.vout.emplace_back(10000000, CScript{} << OP_TRUE);
        const auto ref = MakeTransactionRef(tx);
        BOOST_REQUIRE(wallet.AddToWallet(ref, TxStateInactive{}));
        if (i == 0) historical = COutPoint{ref->GetHash(), 0};
    }
    ProviderPoolEntry source;
    source.outpoint = historical;
    source.purpose = PoolPurpose::OPERATIONAL;
    source.asset = PoolAsset::DGB;
    source.state = PoolEntryState::SPENT;
    source.script_pub_key = script;
    source.dgb_value = DGBSatoshis{10000000};
    source.confirmation_height = 1;
    source.updated_at = 1;
    WalletBatch batch{wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({source}));
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({}));
    std::set<COutPoint> inputs;
    BOOST_REQUIRE(GetPaymasterProviderPoolInputs(wallet, inputs) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(inputs.count(historical) == 1);
    database.history_reads = 0;
    PaymasterInputReservations snapshot{&wallet};
    BOOST_REQUIRE(snapshot.GetProtectedPoolInputs(wallet, inputs) == DatabaseReadStatus::FOUND);
    const auto reads = database.history_reads;
    BOOST_CHECK_EQUAL(reads, 1U);
    BOOST_CHECK(!AvailableCoins(wallet, nullptr, std::nullopt, {}, snapshot).paymaster_safety_unavailable);
    BOOST_CHECK_EQUAL(database.history_reads, reads);
    BOOST_REQUIRE(batch.TxnBegin());
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({source}));
    BOOST_REQUIRE(batch.TxnAbort());
    BOOST_REQUIRE(GetPaymasterProviderPoolInputs(wallet, inputs) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(inputs.count(historical) == 1);
    auto raw = database.MakeBatch();
    BOOST_REQUIRE(raw->Write(std::string{"pmpoolhistoryversion"}, uint16_t{65535}));
    BOOST_CHECK(GetPaymasterProviderPoolInputs(wallet, inputs) == DatabaseReadStatus::UNSUPPORTED_VERSION);
    // Ordinary coin listing stays fail-closed but reports unknown availability
    // rather than an empty wallet.
    const auto unknown = AvailableCoins(wallet);
    BOOST_CHECK(unknown.paymaster_safety_unavailable);
    BOOST_CHECK_EQUAL(unknown.Size(), 0U);
}

BOOST_AUTO_TEST_CASE(announcement_builder_rejects_large_admission_parents_before_publication)
{
    CWallet wallet{m_node.chain.get(), "large-admission", CreateMockableWalletDatabase()};
    LOCK(wallet.cs_wallet);
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    wallet.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Large admission", 1000, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.fee_rate_bps = 0;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{MAX_DD_OUTPUT_CENTS};
    policy.maximum_network_fee = DGBSatoshis{MIN_PAYMASTER_TX_FEE};
    BOOST_REQUIRE_MESSAGE(ValidateProviderPolicy(policy, error), error);
    // Announcements drop creating-transaction witnesses before the size
    // check, so the parent must be large in its non-witness bytes.
    CMutableTransaction parent;
    for (uint32_t i{0}; i < 250; ++i) {
        parent.vin.emplace_back(COutPoint{uint256::ONE, i});
        parent.vin.back().scriptSig = CScript{} << std::vector<unsigned char>(64);
        parent.vin.back().scriptWitness.stack = {std::vector<unsigned char>(64)};
    }
    for (size_t i{0}; i < REQUIRED_ADMISSION_SLOTS; ++i)
        parent.vout.emplace_back(MIN_ADMISSION_DGB_SATOSHIS, identity.identity_script);
    const auto transaction = MakeTransactionRef(parent);
    BOOST_REQUIRE(wallet.AddToWallet(transaction, TxStateInactive{}));
    std::vector<ProviderPoolEntry> pool;
    for (uint32_t i{0}; i < REQUIRED_ADMISSION_SLOTS; ++i) {
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{transaction->GetHash(), i};
        entry.purpose = PoolPurpose::ADMISSION;
        entry.asset = PoolAsset::DGB;
        entry.script_pub_key = identity.identity_script;
        entry.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        entry.confirmation_height = 1;
        entry.updated_at = 1000;
        pool.push_back(entry);
    }
    Announcement announcement;
    BOOST_CHECK(!BuildPaymasterAnnouncement(wallet, identity, policy, pool,
        LookupNumeric("8.8.8.8:12024", 0), Params().GenesisBlock().GetHash(), uint256::ONE,
        1000, FUNDING_MODEL_SPONSORED, announcement, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_ANNOUNCEMENT_TOO_LARGE");
    BOOST_CHECK_GT(GetSerializeSize(announcement), MAX_ANNOUNCEMENT_BYTES);

    parent.vin.resize(1);
    parent.vin.front().scriptSig.clear();
    parent.vin.front().scriptWitness.SetNull();
    parent.vout.push_back(parent.vout.front());
    const auto small_parent = MakeTransactionRef(parent);
    BOOST_REQUIRE(wallet.AddToWallet(small_parent, TxStateInactive{}));
    pool.push_back(pool.back());
    for (uint32_t i{0}; i < pool.size(); ++i) {
        pool[i].outpoint = COutPoint{small_parent->GetHash(), i};
    }
    const auto locked = pool.front().outpoint;
    wallet.LockCoin(locked);
    BOOST_REQUIRE_MESSAGE(BuildPaymasterAnnouncement(wallet, identity, policy, pool,
        LookupNumeric("8.8.8.8:12024", 0), Params().GenesisBlock().GetHash(), uint256::ONE,
        1001, FUNDING_MODEL_SPONSORED, announcement, error), error);
    BOOST_REQUIRE_EQUAL(announcement.admission_slots.size(), REQUIRED_ADMISSION_SLOTS);
    for (const auto& slot : announcement.admission_slots) BOOST_CHECK(slot.dgb_outpoint != locked);
}

BOOST_AUTO_TEST_CASE(legacy_wallet_is_rejected)
{
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_CHECK(!CreatePaymasterIdentity(m_wallet, "Provider", 100, identity, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_REQUIRES_DESCRIPTOR_WALLET");
}

BOOST_AUTO_TEST_CASE(persistent_pause_preserves_policy_and_disables_all_new_provider_work)
{
    ProviderSettings original;
    original.enabled = true;
    original.autostart = true;
    original.operation_mode = ProviderOperationMode::MANUAL;
    original.policy_hash = uint256S("1234");
    original.updated_at = 100;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterSettings(original));
    }
    std::string error;
    const auto before = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!PausePaymasterProvider(m_wallet, true, 0, error));
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
    BOOST_REQUIRE(PausePaymasterProvider(m_wallet, false, 101, error));
    ProviderSettings paused;
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, paused));
    BOOST_CHECK(paused.enabled);
    BOOST_CHECK(!paused.autostart);
    BOOST_CHECK(paused.policy_hash == original.policy_hash);
    BOOST_REQUIRE(PausePaymasterProvider(m_wallet, true, 102, error));
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, paused));
    BOOST_CHECK(!paused.enabled);
    BOOST_CHECK(!paused.autostart);
    BOOST_CHECK(paused.operation_mode == original.operation_mode);
    BOOST_CHECK(paused.policy_hash == original.policy_hash);
    BOOST_REQUIRE(PausePaymasterProvider(m_wallet, true, 103, error));
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, paused));
    BOOST_CHECK(!paused.enabled && !paused.autostart);
}

BOOST_AUTO_TEST_CASE(provider_runtime_settings_are_current_only_and_fail_closed)
{
    constexpr int64_t base_time{100};
    const uint256 policy_hash{uint256S("01")};
    {
        ProviderSettingsV1 outdated;
        outdated.enabled = true;
        outdated.policy_hash = policy_hash;
        outdated.updated_at = base_time;
        auto batch = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(batch->Write(DBKeys::PAYMASTER_SETTINGS, outdated));
    }

    ProviderSettings settings;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_CHECK(batch.ReadPaymasterSettingsWithStatus(settings) ==
                    DatabaseReadStatus::UNSUPPORTED_VERSION);
        BOOST_CHECK_EQUAL(settings.version, 1U);
    }
    BOOST_CHECK(!GetPaymasterProviderSettings(m_wallet, settings));

    std::string error;
    const auto before_outdated =
        GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK(!SetPaymasterProviderRuntimeSettings(
        m_wallet, ProviderOperationMode::MANUAL, true,
        base_time + 1, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=ProviderSettings found=1 expected=2");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before_outdated);
    BOOST_CHECK(!SetPaymasterProviderEnabled(
        m_wallet, false, base_time + 1, error));
    BOOST_CHECK_EQUAL(
        error,
        "PAYMASTER_UNSUPPORTED_PERSISTED_VERSION: record=ProviderSettings found=1 expected=2");
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before_outdated);

    settings = {};
    settings.enabled = false;
    settings.policy_hash = policy_hash;
    settings.updated_at = base_time;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .WritePaymasterSettings(settings));
    }
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, settings));

    BOOST_CHECK(!SetPaymasterProviderRuntimeSettings(
        m_wallet, static_cast<ProviderOperationMode>(255), true,
        base_time + 1, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_INVALID_OPERATION_MODE");
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, settings));
    BOOST_CHECK(settings.operation_mode == ProviderOperationMode::AUTOMATIC);
    BOOST_CHECK(!settings.autostart);
    BOOST_CHECK_EQUAL(settings.updated_at, base_time);

    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderRuntimeSettings(
                              m_wallet, ProviderOperationMode::MANUAL, true,
                              base_time + 2, error),
                          error);
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, settings));
    BOOST_CHECK(settings.operation_mode == ProviderOperationMode::MANUAL);
    BOOST_CHECK(settings.autostart);
    BOOST_CHECK_EQUAL(settings.updated_at, base_time + 2);

    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderRuntimeSettings(
                              m_wallet, ProviderOperationMode::AUTOMATIC,
                              false, base_time + 3, error),
                          error);
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, settings));
    BOOST_CHECK(settings.operation_mode == ProviderOperationMode::AUTOMATIC);
    BOOST_CHECK(!settings.autostart);
    BOOST_CHECK_EQUAL(settings.updated_at, base_time + 3);

    {
        RawProviderSettingsV2 malformed;
        malformed.enabled = true;
        malformed.policy_hash = policy_hash;
        malformed.updated_at = base_time + 4;
        malformed.operation_mode = 2;
        malformed.autostart = true;
        auto batch = m_wallet.GetDatabase().MakeBatch();
        BOOST_REQUIRE(batch->Write(DBKeys::PAYMASTER_SETTINGS, malformed));
    }
    BOOST_CHECK(!GetPaymasterProviderSettings(m_wallet, settings));
}

BOOST_AUTO_TEST_CASE(descriptor_wallet_identity_uses_untweaked_bip86_key)
{
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
    }

    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Community Provider", 100, identity, error));
    BOOST_CHECK_EQUAL(identity.provider_id, GetPaymasterId(identity.identity_key));
    BOOST_CHECK_EQUAL(identity.display_name, "Community Provider");
    CTxDestination destination;
    BOOST_REQUIRE(ExtractDestination(identity.identity_script, destination));
    BOOST_CHECK(std::holds_alternative<WitnessV1Taproot>(destination));

    ProviderIdentityRecord persisted;
    BOOST_REQUIRE(GetPaymasterIdentity(m_wallet, persisted));
    BOOST_CHECK_EQUAL(persisted.provider_id, identity.provider_id);
    CKey key;
    BOOST_REQUIRE(GetPaymasterIdentityKey(m_wallet, key, persisted, error));
    BOOST_CHECK(XOnlyPubKey{key.GetPubKey()} == identity.identity_key);

    ProviderIdentityRecord replay;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Ignored replacement", 101, replay, error));
    BOOST_CHECK_EQUAL(replay.provider_id, identity.provider_id);
    BOOST_CHECK_EQUAL(replay.display_name, identity.display_name);
}

BOOST_AUTO_TEST_CASE(finance_v2_migration_pagination_reorg_and_atomicity)
{
    auto database = CreateMockableWalletDatabase();
    auto& mock = dynamic_cast<MockableDatabase&>(*database);
    ProviderFinanceLedger legacy;
    legacy.genesis_hash = uint256S("01");
    legacy.provider_id = uint256S("02");
    legacy.history_complete_from = 100;
    legacy.updated_at = 100;
    std::string error;
    for (int i = 0; i < 5; ++i) {
        ProviderFinanceEvent event;
        event.event_id = uint256S(strprintf("%064x", i + 10));
        event.transaction_id = uint256S("03");
        event.genesis_hash = legacy.genesis_hash;
        event.provider_id = legacy.provider_id;
        event.kind = ProviderFinanceEventKind::TRANSFER;
        event.funding_model = FundingModel::USER_PAID;
        event.state = ProviderFinanceEventState::CONFIRMED;
        event.created_at = 100;
        event.confirmed_at = 86400 + i;
        event.updated_at = event.confirmed_at;
        event.dd_income = DDCents{3};
        event.dgb_cost = DGBSatoshis{7};
        BOOST_REQUIRE(UpsertProviderFinanceEvent(legacy, event, error));
    }
    BOOST_REQUIRE(database->MakeBatch()->Write(std::string{"pmfinance"}, legacy));
    const auto original = mock.m_records;
    WalletBatch batch{*database};
    mock.m_fail_write_at = mock.m_write_count + 3;
    BOOST_CHECK(!batch.MigratePaymasterFinanceLedger(error));
    BOOST_CHECK(mock.m_records == original);
    mock.m_fail_write_at.reset();
    mock.m_fail_commit = true;
    BOOST_CHECK(!batch.MigratePaymasterFinanceLedger(error));
    BOOST_CHECK(mock.m_records == original);
    mock.m_fail_commit = false;
    BOOST_REQUIRE_MESSAGE(batch.MigratePaymasterFinanceLedger(error), error);
    ProviderFinanceMetadata metadata;
    BOOST_REQUIRE(batch.ReadPaymasterFinanceMetadata(metadata) == DatabaseReadStatus::FOUND);
    BOOST_CHECK_EQUAL(metadata.event_count, 5U);
    BOOST_CHECK_EQUAL(metadata.totals.total.dd_income.value, 15);
    ProviderFinanceQuery query;
    query.now = 86410;
    query.period = ProviderFinancePeriod::ALL;
    query.include_events = true;
    query.limit = 2;
    ProviderFinanceReport report;
    BOOST_REQUIRE_MESSAGE(batch.ReadPaymasterFinanceReport(query, report, error), error);
    BOOST_REQUIRE_EQUAL(report.events.size(), 2U);
    BOOST_CHECK_EQUAL(report.events.front().confirmed_at, 86404);
    BOOST_REQUIRE(!report.next_cursor.empty());
    query.cursor = report.next_cursor;
    BOOST_REQUIRE(batch.ReadPaymasterFinanceReport(query, report, error));
    BOOST_REQUIRE_EQUAL(report.events.size(), 2U);
    BOOST_CHECK_EQUAL(report.events.front().confirmed_at, 86402);
    const auto revision = metadata.revision;
    BOOST_REQUIRE(batch.WritePaymasterFinanceEvents(metadata, {legacy.events.front()}, error));
    BOOST_REQUIRE(batch.ReadPaymasterFinanceMetadata(metadata) == DatabaseReadStatus::FOUND);
    BOOST_CHECK_EQUAL(metadata.revision, revision);
    std::vector<ProviderFinanceEvent> indexed;
    BOOST_REQUIRE(batch.ReadPaymasterFinanceTransactionEvents(uint256S("03"), indexed));
    BOOST_CHECK_EQUAL(indexed.size(), 5U);

    auto changed = legacy.events.back();
    changed.state = ProviderFinanceEventState::INVALIDATED;
    changed.confirmed_at = 0;
    ++changed.updated_at;
    const auto before = mock.m_records;
    mock.m_fail_write_at = mock.m_write_count + 2;
    BOOST_CHECK(!batch.WritePaymasterFinanceEvents(metadata, {changed}, error));
    BOOST_CHECK(mock.m_records == before);
    mock.m_fail_write_at.reset();
    BOOST_REQUIRE_MESSAGE(batch.WritePaymasterFinanceEvents(metadata, {changed}, error), error);
    BOOST_CHECK(!batch.ReadPaymasterFinanceReport(query, report, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_FINANCE_CURSOR_RESTART_REQUIRED");
    query.cursor.clear();
    BOOST_REQUIRE(batch.ReadPaymasterFinanceReport(query, report, error));
    BOOST_CHECK_EQUAL(report.metadata.totals.total.dd_income.value, 12);
    BOOST_CHECK_EQUAL(report.periods[0].total.successful_transfers, 4U);
    changed.state = ProviderFinanceEventState::CONFIRMED;
    changed.confirmed_at = 2 * 86400;
    changed.updated_at = changed.confirmed_at;
    BOOST_REQUIRE(batch.WritePaymasterFinanceEvents(metadata, {changed}, error));
    query.now = changed.confirmed_at;
    BOOST_REQUIRE(batch.ReadPaymasterFinanceReport(query, report, error));
    BOOST_CHECK_EQUAL(report.metadata.totals.total.dd_income.value, 15);
    BOOST_CHECK_EQUAL(report.periods[0].total.successful_transfers, 1U);
    ProviderFinanceLedger reconstructed;
    BOOST_REQUIRE(batch.ReadPaymasterFinanceLedger(reconstructed));
    BOOST_CHECK_EQUAL(reconstructed.events.size(), 5U);
    BOOST_CHECK_EQUAL(reconstructed.daily_totals.size(), 2U);
    auto conflict = changed;
    conflict.dd_income = DDCents{99};
    BOOST_CHECK(!batch.WritePaymasterFinanceEvents(metadata, {conflict}, error));
    // Unsupported headers cannot be overwritten by either API.
    BOOST_REQUIRE(database->MakeBatch()->Write(std::string{"pmfinance"}, uint16_t{999}));
    const auto unsupported = mock.m_records;
    BOOST_CHECK(!batch.MigratePaymasterFinanceLedger(error));
    BOOST_CHECK(!batch.WritePaymasterFinanceLedger(legacy));
    BOOST_CHECK(mock.m_records == unsupported);
}

BOOST_AUTO_TEST_CASE(finance_v2_large_history_uses_bounded_range_reads)
{
    class CountingCursor final : public DatabaseCursor {
        std::unique_ptr<DatabaseCursor> m_cursor;
        size_t& m_rows;
    public:
        CountingCursor(std::unique_ptr<DatabaseCursor> cursor, size_t& rows) : m_cursor{std::move(cursor)}, m_rows{rows} {}
        Status Next(DataStream& key, DataStream& value) override {
            const auto result = m_cursor->Next(key, value);
            if (result == Status::MORE) ++m_rows;
            return result;
        }
    };
    class CountingBatch final : public MockableBatch {
        size_t& m_rows;
    public:
        CountingBatch(MockableData& data, bool& pass, size_t& rows) : MockableBatch(data, pass), m_rows{rows} {}
        std::unique_ptr<DatabaseCursor> GetNewPrefixCursor(Span<const std::byte> prefix) override {
            return std::make_unique<CountingCursor>(MockableBatch::GetNewPrefixCursor(prefix), m_rows);
        }
        std::unique_ptr<DatabaseCursor> GetNewRangeCursor(Span<const std::byte> begin, Span<const std::byte> end) override {
            return std::make_unique<CountingCursor>(MockableBatch::GetNewRangeCursor(begin, end), m_rows);
        }
    };
    class CountingDatabase final : public MockableDatabase {
    public:
        size_t rows{0};
        std::unique_ptr<DatabaseBatch> MakeBatch(bool = true) override {
            return std::make_unique<CountingBatch>(m_records, m_pass, rows);
        }
    } database;
    WalletBatch batch{database};
    ProviderFinanceMetadata initial;
    initial.genesis_hash = uint256S("01");
    initial.provider_id = uint256S("02");
    initial.history_complete_from = 100;
    initial.updated_at = 100;
    std::vector<ProviderFinanceEvent> events;
    events.reserve(100000);
    for (int i = 0; i < 100000; ++i) {
        ProviderFinanceEvent event;
        event.event_id = uint256S(strprintf("%064x", i + 10));
        event.transaction_id = event.event_id;
        event.genesis_hash = initial.genesis_hash;
        event.provider_id = initial.provider_id;
        event.kind = ProviderFinanceEventKind::TRANSFER;
        event.funding_model = FundingModel::USER_PAID;
        event.state = ProviderFinanceEventState::CONFIRMED;
        event.created_at = 100 + i;
        event.confirmed_at = 100 + i;
        event.updated_at = 100 + i;
        event.dd_income = DDCents{3};
        event.dgb_cost = DGBSatoshis{7};
        events.push_back(event);
    }
    std::string error;
    BOOST_REQUIRE_MESSAGE(batch.WritePaymasterFinanceEvents(initial, events, error), error);
    ProviderFinanceQuery query;
    query.now = 100100;
    query.period = ProviderFinancePeriod::ALL;
    query.limit = 17;
    query.include_events = true;
    ProviderFinanceReport report;
    database.rows = 0;
    BOOST_REQUIRE_MESSAGE(batch.ReadPaymasterFinanceReport(query, report, error), error);
    BOOST_CHECK_EQUAL(report.metadata.event_count, 100000U);
    BOOST_CHECK_EQUAL(report.metadata.totals.total.dd_income.value, 300000);
    BOOST_CHECK_EQUAL(report.events.size(), 17U);
    BOOST_CHECK_EQUAL(database.rows, 20U); // Two day buckets, 17 results and one lookahead.
    query.cursor = report.next_cursor;
    database.rows = 0;
    BOOST_REQUIRE(batch.ReadPaymasterFinanceReport(query, report, error));
    BOOST_CHECK_EQUAL(database.rows, 20U);
    BOOST_CHECK_EQUAL(report.events.front().created_at, 100082);
}

BOOST_AUTO_TEST_CASE(finance_reports_reconcile_only_relevant_notifications_and_retry_errors)
{
    class RangeBatch final : public MockableBatch {
        bool& m_block_ranges;
    public:
        RangeBatch(MockableData& rows, bool& pass, bool& block) : MockableBatch(rows, pass), m_block_ranges{block} {}
        std::unique_ptr<DatabaseCursor> GetNewPrefixCursor(Span<const std::byte> prefix) override {
            return m_block_ranges ? nullptr : MockableBatch::GetNewPrefixCursor(prefix);
        }
        std::unique_ptr<DatabaseCursor> GetNewRangeCursor(Span<const std::byte> begin, Span<const std::byte> end) override {
            return m_block_ranges ? nullptr : MockableBatch::GetNewRangeCursor(begin, end);
        }
    };
    class RangeDatabase final : public MockableDatabase {
    public:
        bool block_ranges{false};
        void IncrementUpdateCounter() override { ++nUpdateCounter; }
        std::unique_ptr<DatabaseBatch> MakeBatch(bool = true) override {
            return std::make_unique<RangeBatch>(m_records, m_pass, block_ranges);
        }
    };
    auto database = std::make_unique<RangeDatabase>();
    auto& rows = *database;
    CWallet wallet{m_node.chain.get(), "finance-report-cache", std::move(database)};
    BOOST_REQUIRE(wallet.LoadWallet() == DBErrors::LOAD_OK);
    std::string error;
    {
        LOCK(wallet.cs_wallet);
        wallet.SetLastBlockProcessed(*m_node.chain->getHeight(), m_node.chain->getBlockHash(*m_node.chain->getHeight()));
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        ProviderIdentityRecord identity;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Finance report", 1000, identity, error));
    }
    BOOST_REQUIRE_MESSAGE(ReconcileProviderFinanceReport(wallet, false, error), error);
    rows.block_ranges = true;
    BOOST_CHECK(ReconcileProviderFinanceReport(wallet, true, error)); // Header-only continuation.
    {
        LOCK(wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{rows}.WriteName("cache-fixture", "changed"));
    }
    BOOST_CHECK(ReconcileProviderFinanceReport(wallet, true, error)); // Unrelated wallet writes are irrelevant.
    wallet.NotifyTransactionChanged(uint256S("1234"), CT_UPDATED);
    BOOST_CHECK(!ReconcileProviderFinanceReport(wallet, true, error)); // Relevant work must read its transaction index.
    BOOST_CHECK(!error.empty());
    rows.block_ranges = false;
    BOOST_REQUIRE(ReconcileProviderFinanceReport(wallet, true, error)); // Failed work remains pending.
    {
        LOCK(wallet.cs_wallet);
        wallet.SetLastBlockProcessed(1, uint256S("1234"));
    }
    rows.block_ranges = true;
    BOOST_CHECK(ReconcileProviderFinanceReport(wallet, true, error)); // Wallet transaction notifications carry chain changes.
    rows.block_ranges = false;
    BOOST_REQUIRE(ReconcileProviderFinanceReport(wallet, false, error));
    rows.block_ranges = true;
    BOOST_CHECK(ReconcileProviderFinanceReport(wallet, false, error)); // Unchanged first pages do not scan history either.
    size_t changed{0};
    BOOST_CHECK(!RebuildProviderFinances(wallet, changed, error)); // An explicit restore/rebuild still verifies all records.
    BOOST_CHECK(!ReconcileProviderFinanceReport(wallet, true, error)); // A failed rebuild cannot publish current totals.
    rows.block_ranges = false;
    BOOST_REQUIRE(ReconcileProviderFinanceReport(wallet, true, error));
}

BOOST_AUTO_TEST_CASE(native_finance_status_captures_capital_time_and_typed_failures)
{
    ScopedPaymasterMockTime clock{200000};
    ProviderIdentityRecord identity;
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        const auto height = *m_node.chain->getHeight();
        m_wallet.SetLastBlockProcessed(height, m_node.chain->getBlockHash(height));
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
        BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Native finance", 1000, identity, error));
    }
    std::vector<ProviderPoolEntry> pool;
    const auto add_pool = [&](PoolAsset asset, PoolEntryState state, int64_t amount, int height) {
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{uint256::ONE, uint32_t(pool.size())};
        entry.purpose = PoolPurpose::OPERATIONAL;
        entry.asset = asset;
        entry.state = state;
        entry.script_pub_key = identity.identity_script;
        entry.updated_at = 1000;
        entry.confirmation_height = height;
        entry.origin_commit_key = uint256::ONE;
        if (state == PoolEntryState::RESERVED || state == PoolEntryState::PENDING_SUCCESSOR) entry.reservation_id = uint256::ONE;
        if (asset == PoolAsset::DGB) entry.dgb_value = DGBSatoshis{amount};
        else entry.carrier_value = DDCents{amount};
        pool.push_back(entry);
    };
    add_pool(PoolAsset::DGB, PoolEntryState::AVAILABLE, 1000, 1);
    add_pool(PoolAsset::DGB, PoolEntryState::RESERVED, 2000, 1);
    add_pool(PoolAsset::DGB, PoolEntryState::PENDING_SUCCESSOR, 3000, 0);
    add_pool(PoolAsset::DD_CARRIER, PoolEntryState::AVAILABLE, 103, 1);
    add_pool(PoolAsset::DD_CARRIER, PoolEntryState::RESERVED, 109, 1);
    add_pool(PoolAsset::DD_CARRIER, PoolEntryState::AVAILABLE, 105, 0);
    add_pool(PoolAsset::DD_CARRIER, PoolEntryState::RELEASED, 9000, 1);
    auto& database = m_wallet.GetDatabase();
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{database}.WritePaymasterProviderPool(pool));
        BOOST_REQUIRE(database.MakeBatch()->Erase(DBKeys::PAYMASTER_BACKUP_STATUS));
    }
    ProviderFinanceQuery query;
    query.period = ProviderFinancePeriod::ALL;
    query.now = 12345;
    auto captured = CaptureProviderFinanceStatus(m_wallet, query);
    const auto* observed = std::get_if<ProviderFinanceStatus>(&captured);
    BOOST_REQUIRE(observed);
    BOOST_CHECK(observed->provider_id == identity.provider_id);
    BOOST_CHECK_EQUAL(observed->query.now, 12345);
    // The absent legacy reminder is created at the observation time, even
    // though the wall clock is later. It is not missing or zero-valued data.
    BOOST_CHECK_EQUAL(observed->backup.reminder_updated_at, 12345);
    BOOST_CHECK(observed->backup_required);
    BOOST_CHECK_EQUAL(observed->pool_capital.dgb_available.value, 1000);
    BOOST_CHECK_EQUAL(observed->pool_capital.dgb_reserved.value, 2000);
    BOOST_CHECK_EQUAL(observed->pool_capital.dgb_pending.value, 3000);
    BOOST_CHECK_EQUAL(observed->pool_capital.carrier_base.value, 300);
    BOOST_CHECK_EQUAL(observed->pool_capital.carrier_earned.value, 17);
    BOOST_CHECK_EQUAL(observed->pool_capital.carrier_withdrawable.value, 3);
    BOOST_CHECK_EQUAL(observed->pool_capital.pending_maintenance_transactions, 0U);
    BOOST_CHECK_EQUAL(observed->report.periods[size_t(ProviderFinancePeriod::ALL)].total.successful_transfers, 0U);
    BOOST_CHECK_EQUAL(observed->average_service_fee[size_t(ProviderFinancePeriod::ALL)].value, 0);
    if (observed->valuation) BOOST_CHECK_EQUAL(observed->valuation->time, query.now);
    const ProviderFinanceStatus snapshot = *observed;
    const auto before = database.nUpdateCounter.load();
    query.limit = 0;
    captured = CaptureProviderFinanceStatus(m_wallet, query);
    const auto* failure = std::get_if<ProviderFinanceStatusFailure>(&captured);
    BOOST_REQUIRE(failure);
    BOOST_CHECK(failure->kind == ErrorKind::INVALID_INPUT);
    BOOST_CHECK_EQUAL(failure->code, "PAYMASTER_INVALID_FINANCE_QUERY");
    BOOST_CHECK(!failure->disposition);
    query.limit = 100;
    query.include_events = true;
    query.cursor = "not-a-cursor";
    captured = CaptureProviderFinanceStatus(m_wallet, query);
    failure = std::get_if<ProviderFinanceStatusFailure>(&captured);
    BOOST_REQUIRE(failure);
    BOOST_CHECK(failure->kind == ErrorKind::INVALID_INPUT);
    BOOST_CHECK_EQUAL(failure->code, "PAYMASTER_FINANCE_CURSOR_INVALID");
    BOOST_REQUIRE(failure->disposition);
    BOOST_CHECK(*failure->disposition == ErrorDisposition::USER_DECISION);
    BOOST_CHECK_EQUAL(database.nUpdateCounter.load(), before);
    query.include_events = false;
    query.cursor.clear();
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_BACKUP_STATUS, uint8_t{0}));
    }
    captured = CaptureProviderFinanceStatus(m_wallet, query);
    failure = std::get_if<ProviderFinanceStatusFailure>(&captured);
    BOOST_REQUIRE(failure);
    BOOST_CHECK(failure->kind == ErrorKind::WALLET);
    BOOST_CHECK_EQUAL(failure->code, "PAYMASTER_INVALID_BACKUP_STATUS");
    BOOST_CHECK(!failure->disposition);
    // A failed observation neither replaces a previous valid snapshot with
    // zero values nor changes the retained capital or payment authority.
    BOOST_CHECK_EQUAL(snapshot.pool_capital.carrier_withdrawable.value, 3);
    BOOST_CHECK_EQUAL(snapshot.backup.reminder_updated_at, 12345);
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{database}.WritePaymasterBackupStatus(snapshot.backup));
        std::vector<ProviderPoolEntry> saved;
        BOOST_REQUIRE(WalletBatch{database}.ReadPaymasterProviderPool(saved));
        BOOST_REQUIRE_EQUAL(saved.size(), pool.size());
        for (size_t i = 0; i < pool.size(); ++i) {
            BOOST_CHECK(saved[i].outpoint == pool[i].outpoint);
            BOOST_CHECK(saved[i].state == pool[i].state);
            BOOST_CHECK(saved[i].reservation_id == pool[i].reservation_id);
        }
    }
}

BOOST_AUTO_TEST_CASE(provider_backup_serializes_copy_completion_and_configuration)
{
    auto database = std::make_unique<ObservedBackupDatabase>();
    auto& observed = *database;
    CWallet wallet{m_node.chain.get(), "paymaster-backup-serialization", std::move(database)};
    BOOST_REQUIRE(wallet.LoadWallet() == DBErrors::LOAD_OK);
    {
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
    }
    const int64_t now = GetTime();
    std::string error;
    ProviderIdentityRecord identity;
    BOOST_REQUIRE_MESSAGE(CreatePaymasterIdentity(wallet, "Backup Provider", now, identity, error), error);
    MockableData copied;
    observed.on_backup = [&] {
        // The GUI calls CWallet directly. Its backend copy must hold the same
        // wallet lock as the completion marker, even without the RPC wrapper.
        const bool configuration_can_interleave = std::async(std::launch::async, [&] {
            TRY_LOCK(wallet.cs_wallet, configuration_lock);
            return configuration_lock.owns_lock();
        }).get();
        BOOST_CHECK(!configuration_can_interleave);
        copied = observed.m_records;
    };
    BOOST_REQUIRE(wallet.BackupWallet("unused-mock-destination"));
    ProviderBackupStatus status;
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(wallet, status, now, error));
    BOOST_CHECK(!ProviderBackupRequired(status));
    MockableDatabase backup{copied};
    BOOST_REQUIRE(WalletBatch{backup}.ReadPaymasterBackupStatus(status));
    BOOST_CHECK(ProviderBackupRequired(status));

    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{1000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, now, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(wallet, status, now, error));
    BOOST_CHECK(ProviderBackupRequired(status));
    BOOST_REQUIRE(AcknowledgePaymasterProviderExternalBackup(wallet, status.reminder_updated_at, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(wallet, status, now, error));
    BOOST_CHECK(!ProviderBackupRequired(status));
}

BOOST_AUTO_TEST_CASE(announcement_sequence_corruption_is_never_absence)
{
    LOCK(m_wallet.cs_wallet);
    auto& database = GetMockableDatabase(m_wallet);
    WalletBatch batch{database};
    uint64_t sequence{0};
    BOOST_CHECK(batch.ReadPaymasterAnnouncementSequenceWithStatus(sequence) == DatabaseReadStatus::NOT_FOUND);
    BOOST_REQUIRE(batch.WritePaymasterAnnouncementSequence(17));
    BOOST_CHECK(batch.ReadPaymasterAnnouncementSequenceWithStatus(sequence) == DatabaseReadStatus::FOUND);
    BOOST_CHECK_EQUAL(sequence, 17U);
    BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_ANNOUNCE_SEQ, uint8_t{0}));
    const auto unreadable = database.m_records;
    BOOST_CHECK(batch.ReadPaymasterAnnouncementSequenceWithStatus(sequence) == DatabaseReadStatus::READ_ERROR);
    BOOST_CHECK(!batch.ReadPaymasterAnnouncementSequence(sequence));
    BOOST_CHECK(database.m_records == unreadable);
    BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_ANNOUNCE_SEQ, uint64_t{0}));
    BOOST_CHECK(batch.ReadPaymasterAnnouncementSequenceWithStatus(sequence) == DatabaseReadStatus::READ_ERROR);
}

BOOST_AUTO_TEST_CASE(provider_finance_and_backup_metadata_follow_the_identity)
{
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
    }

    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(
        m_wallet, "Finance Provider", 100, identity, error));

    ProviderFinanceLedger finance;
    ProviderBackupStatus backup_status;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterFinanceLedger(finance));
        BOOST_REQUIRE(batch.ReadPaymasterBackupStatus(backup_status));
    }
    BOOST_CHECK_EQUAL(finance.provider_id, identity.provider_id);
    BOOST_CHECK_EQUAL(finance.genesis_hash, Params().GenesisBlock().GetHash());
    BOOST_CHECK_EQUAL(finance.history_complete_from, 100);
    BOOST_CHECK(finance.events.empty());
    BOOST_CHECK_EQUAL(backup_status.genesis_hash,
                      Params().GenesisBlock().GetHash());
    BOOST_CHECK_EQUAL(backup_status.provider_id, identity.provider_id);
    BOOST_CHECK(ProviderBackupRequired(backup_status));

    ProviderFinanceEvent event;
    event.event_id = uint256S("31");
    event.genesis_hash = finance.genesis_hash;
    event.provider_id = identity.provider_id;
    event.kind = ProviderFinanceEventKind::TRANSFER;
    event.state = ProviderFinanceEventState::CONFIRMED;
    event.funding_model = FundingModel::USER_PAID;
    event.transaction_id = uint256S("32");
    event.dd_income = DDCents{3};
    event.dgb_cost = DGBSatoshis{7};
    event.created_at = 101;
    event.confirmed_at = 102;
    event.updated_at = 102;
    BOOST_REQUIRE(UpsertProviderFinanceEvent(finance, event, error));
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterFinanceLedger(finance));

        // Store representative operator configuration and pool state before
        // taking the database snapshot. This proves that a full-wallet copy
        // preserves more than the public provider id and accounting totals.
        ProviderPolicy policy;
        policy.funding_models = FUNDING_MODEL_USER_PAID;
        policy.fee_rate_bps = 40;
        policy.maximum_user_paid_service_fee = DDCents{100};
        policy.min_payment = DDCents{100};
        policy.max_payment = DDCents{100000};
        policy.maximum_network_fee = DGBSatoshis{1000};
        BOOST_REQUIRE(batch.WritePaymasterPolicy(policy));
        ProviderSettings settings;
        settings.enabled = true;
        settings.policy_hash = GetProviderPolicyHash(policy);
        settings.updated_at = 103;
        BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
        FundingSafetyLimits limits;
        limits.maximum_network_fee_per_transaction = DGBSatoshis{1000};
        limits.maximum_reserved_network_fee = DGBSatoshis{2000};
        limits.maximum_network_fee_per_hour = DGBSatoshis{5000};
        limits.maximum_network_fee_per_day = DGBSatoshis{10000};
        limits.maximum_completed_per_hour = 5;
        limits.maximum_completed_per_day = 25;
        ProviderSafetyPolicy safety;
        safety.user_paid = limits;
        safety.maximum_active_quotes_total = 16;
        safety.maximum_active_quotes_per_netgroup = 4;
        safety.maximum_active_quotes_per_recipient = 2;
        safety.maximum_quote_requests_per_netgroup_per_minute = 10;
        safety.updated_at = 103;
        BOOST_REQUIRE(batch.WritePaymasterProviderSafetyPolicy(safety));
        ProviderLiquidityPolicy liquidity;
        liquidity.target_admission_carriers = 3;
        liquidity.target_operational_carriers = 1;
        liquidity.updated_at = 103;
        BOOST_REQUIRE(batch.WritePaymasterLiquidityPolicy(liquidity));
        ProviderPoolEntry pool_entry;
        pool_entry.outpoint = COutPoint{uint256S("33"), 0};
        pool_entry.purpose = PoolPurpose::ADMISSION;
        pool_entry.asset = PoolAsset::DGB;
        pool_entry.script_pub_key = identity.identity_script;
        pool_entry.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        pool_entry.confirmation_height = 1;
        pool_entry.updated_at = 103;
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({pool_entry}));
    }

    // A full wallet-database copy carries identity and accounting records. It
    // is taken before the source marks backup completion, so restoring it will
    // deliberately request a fresh backup on the new system.
    auto backup_snapshot = DuplicateMockDatabase(m_wallet.GetDatabase());
    WalletBatch backup_batch{*backup_snapshot};
    ProviderIdentityRecord restored_identity;
    ProviderFinanceLedger restored_finance;
    ProviderBackupStatus restored_backup;
    ProviderPolicy restored_policy;
    ProviderSettings restored_settings;
    ProviderSafetyPolicy restored_safety;
    ProviderLiquidityPolicy restored_liquidity;
    std::vector<ProviderPoolEntry> restored_pool;
    BOOST_REQUIRE(backup_batch.ReadPaymasterIdentity(restored_identity));
    BOOST_REQUIRE(backup_batch.ReadPaymasterFinanceLedger(restored_finance));
    BOOST_REQUIRE(backup_batch.ReadPaymasterBackupStatus(restored_backup));
    BOOST_REQUIRE(backup_batch.ReadPaymasterPolicy(restored_policy));
    BOOST_REQUIRE(backup_batch.ReadPaymasterSettings(restored_settings));
    BOOST_REQUIRE(backup_batch.ReadPaymasterProviderSafetyPolicy(
        restored_safety));
    BOOST_REQUIRE(backup_batch.ReadPaymasterLiquidityPolicy(
        restored_liquidity));
    BOOST_REQUIRE(backup_batch.ReadPaymasterProviderPool(restored_pool));
    BOOST_CHECK_EQUAL(restored_identity.provider_id, identity.provider_id);
    BOOST_CHECK_EQUAL(restored_backup.genesis_hash,
                      Params().GenesisBlock().GetHash());
    BOOST_REQUIRE_EQUAL(restored_finance.events.size(), 1U);
    BOOST_CHECK_EQUAL(restored_finance.events.front().dd_income.value, 3);
    BOOST_CHECK_EQUAL(restored_settings.policy_hash,
                      GetProviderPolicyHash(restored_policy));
    BOOST_CHECK_EQUAL(
        restored_policy.maximum_user_paid_service_fee.value, 100);
    BOOST_CHECK(restored_settings.enabled);
    BOOST_CHECK_EQUAL(
        restored_safety.user_paid.maximum_network_fee_per_transaction.value,
        1000);
    BOOST_CHECK_EQUAL(restored_liquidity.target_operational_carriers, 1);
    BOOST_REQUIRE_EQUAL(restored_pool.size(), 1U);
    BOOST_CHECK(restored_pool.front().outpoint == COutPoint(uint256S("33"), 0));
    BOOST_CHECK(ProviderBackupRequired(restored_backup));

    ProviderPolicy legacy_policy = restored_policy;
    legacy_policy.version = ProviderPolicy::LEGACY_VERSION;
    legacy_policy.maximum_user_paid_service_fee = DDCents{0};
    // Inject a legacy codec fixture; a restored copy must not advance the
    // original provider checkpoint while testing deserialization.
    BOOST_REQUIRE(backup_snapshot->MakeBatch()->Write(DBKeys::PAYMASTER_POLICY, legacy_policy));
    ProviderPolicy legacy_restored;
    BOOST_REQUIRE(backup_batch.ReadPaymasterPolicy(legacy_restored));
    BOOST_CHECK_EQUAL(legacy_restored.version, 1);
    BOOST_CHECK_EQUAL(legacy_restored.maximum_user_paid_service_fee.value, 0);

    BOOST_REQUIRE(MarkPaymasterProviderBackupCompleted(m_wallet, 103, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(
        m_wallet, backup_status, 103, error));
    BOOST_CHECK(!ProviderBackupRequired(backup_status));

    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{1000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 104, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(
        m_wallet, backup_status, 104, error));
    BOOST_CHECK_EQUAL(backup_status.reminder_updated_at, 104);
    BOOST_CHECK(ProviderBackupRequired(backup_status));

    // Even a material change recorded in the same timestamp second as a
    // completed backup must request a new backup.
    BOOST_REQUIRE(MarkPaymasterProviderBackupCompleted(m_wallet, 104, error));
    policy.fee_rate_bps = 60;
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 104, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(
        m_wallet, backup_status, 104, error));
    BOOST_CHECK_EQUAL(backup_status.reminder_updated_at, 105);
    BOOST_CHECK(ProviderBackupRequired(backup_status));

    BOOST_REQUIRE(AcknowledgePaymasterProviderExternalBackup(
        m_wallet, 105, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(
        m_wallet, backup_status, 105, error));
    BOOST_CHECK(!ProviderBackupRequired(backup_status));
    BOOST_CHECK_EQUAL(backup_status.external_backup_acknowledged_at, 105);

    BOOST_REQUIRE(SetPaymasterProviderRuntimeSettings(
        m_wallet, ProviderOperationMode::MANUAL, true, 106, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(
        m_wallet, backup_status, 106, error));
    BOOST_CHECK_EQUAL(backup_status.reminder_updated_at, 106);
    BOOST_CHECK(ProviderBackupRequired(backup_status));

    BOOST_REQUIRE(MarkPaymasterProviderBackupCompleted(m_wallet, 106, error));
    BOOST_REQUIRE(SetPaymasterProviderEnabled(m_wallet, false, 107, error));
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(
        m_wallet, backup_status, 107, error));
    BOOST_CHECK_EQUAL(backup_status.reminder_updated_at, 107);
    BOOST_CHECK(ProviderBackupRequired(backup_status));
}

BOOST_AUTO_TEST_CASE(watch_only_and_external_signer_wallets_are_rejected)
{
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    }
    BOOST_CHECK(!CheckPaymasterProviderWallet(m_wallet, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_REQUIRES_PRIVATE_KEYS");
}

BOOST_AUTO_TEST_CASE(external_signer_wallet_is_rejected)
{
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetWalletFlag(WALLET_FLAG_EXTERNAL_SIGNER);
    }
    BOOST_CHECK(!CheckPaymasterProviderWallet(m_wallet, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_REJECTS_EXTERNAL_SIGNER");
}

BOOST_AUTO_TEST_CASE(provider_stop_waits_for_work_without_bypassing_exclusion)
{
    using namespace paymaster_rpc::internal;
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet provider_wallet{m_node.chain.get(), "stop-test", CreateMockableWalletDatabase()};
    ProviderIdentityRecord identity;
    std::string error;
    {
        LOCK(provider_wallet.cs_wallet);
        provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider_wallet.SetupDescriptorScriptPubKeyMans();
        BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "Stop test", 100, identity, error));
    }
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.wallets.emplace_back(&provider_wallet, [](CWallet*) {});
    context.paymaster = &manager;
    JSONRPCRequest request;
    request.context = &context;
    request.params = UniValue{UniValue::VARR};
    UniValue options{UniValue::VOBJ};
    options.pushKV("persistent", true);
    options.pushKV("pause_setup", true);
    request.params.push_back(options);
    for (const std::string scenario : {"success", "timeout", "database_failure"}) {
        ProviderSettings settings;
        settings.enabled = settings.autostart = true;
        settings.policy_hash = uint256::ONE;
        settings.updated_at = 100;
        {
            LOCK(provider_wallet.cs_wallet);
            WalletBatch batch{provider_wallet.GetDatabase()};
            BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
            ProviderLiquidityPolicy liquidity;
            liquidity.automatic_replenishment = true;
            liquidity.paid_maintenance_approved = true;
            liquidity.maximum_maintenance_fee_per_transaction = DGBSatoshis{10000000};
            liquidity.maximum_maintenance_fee_per_hour = DGBSatoshis{20000000};
            liquidity.maximum_maintenance_fee_per_day = DGBSatoshis{30000000};
            liquidity.updated_at = 100;
            BOOST_REQUIRE(batch.WritePaymasterLiquidityPolicy(liquidity));
        }
        std::optional<ProviderWorkGuard> owner;
        owner.emplace(manager, provider_wallet.GetName(), identity.provider_id, false);
        BOOST_REQUIRE(owner->Acquired());
        BOOST_REQUIRE(manager.RequestProviderStart(provider_wallet.GetName(), identity.provider_id));
        const auto before = GetMockableDatabase(provider_wallet).m_records;
        if (scenario == "timeout") {
            BOOST_CHECK_EXCEPTION(stoppaymaster().HandleRequest(request), UniValue,
                [](const UniValue& exception) {
                    return exception.find_value("message").get_str() == "PAYMASTER_PROVIDER_BUSY";
                });
            BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == before);
            BOOST_CHECK(manager.HasRequestedProviderStart(provider_wallet.GetName(), identity.provider_id));
            BOOST_CHECK(!manager.TryBeginProviderWork(provider_wallet.GetName(), identity.provider_id, false));
            owner.reset();
        } else if (scenario == "database_failure") {
            owner.reset();
            auto& db = GetMockableDatabase(provider_wallet);
            db.FailWriteAt(0);
            BOOST_CHECK_EXCEPTION(stoppaymaster().HandleRequest(request), UniValue,
                [](const UniValue& exception) {
                    return exception.find_value("message").get_str() == "PAYMASTER_DATABASE_WRITE";
                });
            db.ClearFailureInjection();
            BOOST_CHECK(db.m_records == before);
            BOOST_CHECK(manager.HasRequestedProviderStart(provider_wallet.GetName(), identity.provider_id));
            ProviderWorkGuard after_failure{manager, provider_wallet.GetName(), identity.provider_id, false};
            BOOST_CHECK(after_failure.Acquired());
        } else {
            std::promise<void> entered;
            std::future<UniValue> stopped;
            {
                // Priority must register even while the current work holds
                // the wallet mutex; fetching identity first would block it.
                LOCK(provider_wallet.cs_wallet);
                stopped = std::async(std::launch::async, [&] {
                    entered.set_value();
                    return stoppaymaster().HandleRequest(request);
                });
                entered.get_future().wait();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                while (manager.RequestProviderStart(provider_wallet.GetName(), identity.provider_id) &&
                       std::chrono::steady_clock::now() < deadline) {
                    UninterruptibleSleep(std::chrono::milliseconds{1});
                }
                BOOST_CHECK(!manager.RequestProviderStart(provider_wallet.GetName(), identity.provider_id));
            }
            BOOST_CHECK(stopped.wait_for(std::chrono::milliseconds{150}) == std::future_status::timeout);
            // Other wallets remain independent while this stop waits.
            ProviderWorkGuard other{manager, "other-wallet", uint256::ONE, false};
            BOOST_CHECK(other.Acquired());
            owner.reset();
            BOOST_REQUIRE(stopped.get().find_value("running").isFalse());
        }
        BOOST_REQUIRE(stoppaymaster().HandleRequest(request).find_value("running").isFalse());
        BOOST_CHECK(!manager.HasRequestedProviderStart(provider_wallet.GetName(), identity.provider_id));
        BOOST_REQUIRE(GetPaymasterProviderSettings(provider_wallet, settings));
        BOOST_CHECK(!settings.enabled && !settings.autostart);
        // Stop preserves refill preferences for explicit resumption, but
        // neither automatic service nor finite setup may execute afterwards.
        ProviderLiquidityPolicy liquidity;
        {
            LOCK(provider_wallet.cs_wallet);
            BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.ReadPaymasterLiquidityPolicy(liquidity));
        }
        BOOST_CHECK(liquidity.automatic_replenishment && liquidity.paid_maintenance_approved);
        const auto stopped_records = GetMockableDatabase(provider_wallet).m_records;
        RunPaymasterProviderServiceCycle(context, provider_wallet);
        RunPaymasterPoolPreparation(context, provider_wallet);
        BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == stopped_records);
        BOOST_CHECK(provider_wallet.mapWallet.empty());
        BOOST_CHECK(!manager.IsProviderRunning(provider_wallet.GetName(), identity.provider_id));
    }
}

BOOST_AUTO_TEST_CASE(direct_submit_holds_stop_exclusion_through_processing)
{
    class SubmitBarrierDatabase final : public MockableDatabase {
    public:
        std::function<void()> on_batch;
        std::unique_ptr<DatabaseBatch> MakeBatch(bool flush = true) override
        {
            if (on_batch) on_batch();
            return MockableDatabase::MakeBatch(flush);
        }
    };
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    auto database = std::make_unique<SubmitBarrierDatabase>();
    auto& observed = *database;
    CWallet wallet{m_node.chain.get(), "direct-submit-stop", std::move(database)};
    ProviderIdentityRecord identity;
    std::string error;
    {
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        wallet.SetLastBlockProcessed(*m_node.chain->getHeight(),
            m_node.chain->getBlockHash(*m_node.chain->getHeight()));
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Direct submit stop", 1000, identity, error));
        ProviderSettings settings;
        settings.enabled = settings.autostart = true;
        settings.policy_hash = uint256::ONE;
        settings.updated_at = 1001;
        BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.WritePaymasterSettings(settings));
    }
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    CMutableTransaction transaction;
    transaction.vin.emplace_back(COutPoint{uint256::ONE, 0});
    transaction.vout.emplace_back(0, identity.identity_script);
    PartiallySignedTransaction psbt{transaction};
    {
        paymaster_app::ProviderWorkGuard owner{manager, wallet.GetName(), identity.provider_id, false};
        BOOST_REQUIRE(owner.Acquired());
        const auto before = observed.m_records;
        BOOST_CHECK_EXCEPTION(paymaster_app::SubmitPaymasterTransaction(context, wallet, psbt,
            paymaster_app::ExecutionMode::MANUAL), ApplicationError,
            [](const ApplicationError& failure) { return failure.code == "PAYMASTER_PROVIDER_SERVICE_BUSY"; });
        BOOST_CHECK(observed.m_records == before);
    }
    std::promise<void> entered, release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future();
    std::atomic<int> batches{0};
    observed.on_batch = [&] {
        // Identity lookup precedes the guard. Pause the first processing read,
        // after that guard has been acquired and before any authority changes.
        if (++batches == 2) {
            entered.set_value();
            release_future.wait();
        }
    };
    auto submitted = std::async(std::launch::async, [&] {
        try {
            paymaster_app::SubmitPaymasterTransaction(context, wallet, psbt, paymaster_app::ExecutionMode::MANUAL);
        } catch (const ApplicationError& failure) {
            return std::make_pair(failure.code, std::string{failure.what()});
        }
        return std::pair<std::string, std::string>{};
    });
    const bool reached = entered_future.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
    // Probe the independent manager slot: waiting on cs_wallet alone must
    // never make an unguarded submit look serialized with stop.
    const bool competing_work = manager.TryBeginProviderWork(wallet.GetName(), identity.provider_id, false);
    if (competing_work) manager.EndProviderWork(wallet.GetName());
    auto stopped = std::async(std::launch::async, [&] {
        return paymaster_app::StopPaymaster(context, wallet, true, true);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    bool stop_priority{false};
    while (std::chrono::steady_clock::now() < deadline) {
        if (!manager.RequestProviderStart(wallet.GetName(), identity.provider_id)) {
            stop_priority = true;
            break;
        }
        UninterruptibleSleep(std::chrono::milliseconds{1});
    }
    const bool waited = stopped.wait_for(std::chrono::milliseconds{100}) == std::future_status::timeout;
    // Always release the worker before assertions or future destruction.
    release.set_value();
    const auto failure = submitted.get();
    stopped.get();
    observed.on_batch = {};
    BOOST_CHECK(reached);
    BOOST_CHECK(!competing_work);
    BOOST_CHECK(stop_priority);
    BOOST_CHECK(waited);
    BOOST_CHECK_EQUAL(failure.first, "PAYMASTER_APPLICATION_ERROR");
    BOOST_CHECK_EQUAL(failure.second, "No persistent Paymaster template matches this PSBT");
    ProviderSettings settings;
    BOOST_REQUIRE(GetPaymasterProviderSettings(wallet, settings));
    BOOST_CHECK(!settings.enabled && !settings.autostart);
    BOOST_CHECK(wallet.mapWallet.empty());
    BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
}

BOOST_AUTO_TEST_CASE(maintenance_cancellation_is_selected_atomic_and_signature_safe)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Cancel reserve work", 100, identity, error));
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderLiquidityPolicy liquidity;
    liquidity.automatic_replenishment = liquidity.paid_maintenance_approved = true;
    liquidity.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
    liquidity.maximum_maintenance_fee_per_hour = DGBSatoshis{100000000};
    liquidity.maximum_maintenance_fee_per_day = DGBSatoshis{200000000};
    liquidity.updated_at = 100;
    BOOST_REQUIRE(batch.WritePaymasterLiquidityPolicy(liquidity));
    ProviderMaintenanceLedger ledger;
    std::vector<uint256> ids;
    for (auto kind : {ProviderMaintenanceKind::REPLENISH_DGB, ProviderMaintenanceKind::REPLENISH_CARRIER,
                      ProviderMaintenanceKind::PREPARE_DGB, ProviderMaintenanceKind::PREPARE_CARRIER}) {
        ProviderMaintenanceRecord record;
        record.kind = kind;
        record.operation_id = GetRandHash();
        record.plan_id = GetRandHash();
        record.maximum_fee = DGBSatoshis{20000000};
        record.created_at = record.updated_at = 1000;
        if (record.IsPreparation()) {
            record.preparation_authorization = GetRandHash();
            record.preparation_request = GetRandHash();
            record.preparation_error = "PAYMASTER_POOL_WAITING_FUNDS";
        }
        const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "uncreated funding");
        BOOST_REQUIRE(destination);
        ProviderMaintenanceOutput output;
        output.purpose = PoolPurpose::OPERATIONAL;
        output.script_pub_key = GetScriptForDestination(*destination);
        const bool carrier = kind == ProviderMaintenanceKind::REPLENISH_CARRIER || kind == ProviderMaintenanceKind::PREPARE_CARRIER;
        output.asset = carrier ? PoolAsset::DD_CARRIER : PoolAsset::DGB;
        output.dgb_value = DGBSatoshis{carrier ? 0 : 20000000};
        output.carrier_value = DDCents{carrier ? 200 : 0};
        record.outputs = {output};
        ledger.records.push_back(record);
        ids.push_back(record.operation_id);
    }
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    auto& db = GetMockableDatabase(m_wallet);
    const auto before = db.m_records;
    PaymasterMaintenanceCancellation result;
    BOOST_REQUIRE(CancelPaymasterMaintenance(m_wallet, ids, false, {}, 2000, result, error));
    BOOST_CHECK_EQUAL(result.released_fee_budget, 80000000);
    const auto plan = result.plan_id;
    BOOST_CHECK(db.m_records == before);
    for (const std::vector<uint256>& invalid : {std::vector<uint256>{}, {ids[0], ids[0]}, {uint256{}}, {GetRandHash()}})
        BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, invalid, false, {}, 2000, result, error));
    BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, {ids[0]}, true, plan, 2000, result, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_PLAN_CHANGED");
    BOOST_CHECK(db.m_records == before);
    // Selection changes, new journal state and changed approval invalidate a preview.
    auto changed = ledger;
    changed.records.front().maximum_fee = DGBSatoshis{10000000};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(changed));
    BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, ids, true, plan, 2000, result, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_PLAN_CHANGED");
    for (auto state : {ProviderMaintenanceState::BROADCAST, ProviderMaintenanceState::FAILED, ProviderMaintenanceState::CONFIRMED}) {
        changed = ledger;
        changed.records.front().state = state;
        changed.records.front().transaction_id = GetRandHash();
        BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(changed));
        const auto saved = db.m_records;
        BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, ids, false, {}, 2000, result, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_NOT_CANCELLABLE");
        BOOST_CHECK(db.m_records == saved);
        // Independent uncreated work remains cancellable alongside a signed sibling.
        BOOST_REQUIRE(CancelPaymasterMaintenance(m_wallet, {ids[1]}, false, {}, 2000, result, error));
    }
    changed = ledger;
    changed.records.front().kind = ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS;
    changed.records.front().source_inputs = {COutPoint{GetRandHash(), 0}};
    changed.records.front().withdrawal_excess_amount = DDCents{100};
    changed.records.front().withdrawal_excess_script_pub_key = ledger.records.back().outputs.front().script_pub_key;
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(changed));
    BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, ids, false, {}, 2000, result, error));
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    CMutableTransaction funding;
    // A signed sibling's journal is also evidence, even with a missing wallet tx.
    changed = ledger;
    auto sibling = ledger.records.front();
    sibling.operation_id = GetRandHash(); sibling.plan_id = GetRandHash();
    sibling.state = ProviderMaintenanceState::BROADCAST; sibling.transaction_id = GetRandHash();
    changed.records.push_back(sibling);
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(changed));
    BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, ids, false, {}, 2000, result, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    funding.vin.emplace_back(COutPoint{GetRandHash(), 0});
    funding.vout.emplace_back(1, ledger.records.front().outputs.front().script_pub_key);
    const auto tx = MakeTransactionRef(funding);
    BOOST_REQUIRE(m_wallet.AddToWallet(tx, TxStateInactive{}));
    const auto signed_before = db.m_records;
    BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, ids, true, plan, 2000, result, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS");
    BOOST_CHECK(db.m_records == signed_before);
    m_wallet.mapWallet.erase(tx->GetHash()); // Synthetic lost-reply fixture only.
    BOOST_REQUIRE(CancelPaymasterMaintenance(m_wallet, ids, false, {}, 2000, result, error));
    const auto current_plan = result.plan_id;
    const auto before_write = db.m_records;
    for (size_t fail_at : {0U, 1U, 2U}) {
        db.FailWriteAt(fail_at);
        BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, ids, true, current_plan, 2000, result, error));
        db.ClearFailureInjection();
        BOOST_CHECK(db.m_records == before_write);
    }
    BOOST_REQUIRE_MESSAGE(CancelPaymasterMaintenance(m_wallet, ids, true, current_plan, 2000, result, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    for (const auto& record : ledger.records) {
        BOOST_CHECK(record.state == ProviderMaintenanceState::RELEASED);
        BOOST_CHECK(record.preparation_error.empty());
    }
    BOOST_REQUIRE(batch.ReadPaymasterLiquidityPolicy(liquidity));
    BOOST_CHECK(!liquidity.automatic_replenishment);
    BOOST_CHECK(liquidity.paid_maintenance_approved);
    BOOST_CHECK(m_wallet.mapWallet.empty());
    BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, ids, true, current_plan, 2000, result, error));
    // A commit failure can advance the external checkpoint. Preserve the
    // existing restore guard instead of allowing a blind fresh retry.
    ledger.records.front().state = ProviderMaintenanceState::PLANNED;
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    const std::vector<uint256> retry_ids{ids.front()};
    BOOST_REQUIRE(CancelPaymasterMaintenance(m_wallet, retry_ids, false, {}, 2000, result, error));
    const auto retry_plan = result.plan_id;
    const auto before_commit = db.m_records;
    {
        PaymasterFinalCommitFailure failure{db};
        BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, retry_ids, true, retry_plan, 2000, result, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
        BOOST_REQUIRE(failure.Armed());
    }
    BOOST_REQUIRE(db.m_records.count(PaymasterCheckpointIntentKey()));
    BOOST_CHECK(WithoutPaymasterCheckpointIntent(db.m_records) == before_commit);
    BOOST_CHECK(!CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error));
    BOOST_CHECK(!CancelPaymasterMaintenance(m_wallet, retry_ids, true, retry_plan, 2000, result, error));
}

BOOST_AUTO_TEST_CASE(maintenance_cancellation_rpc_keeps_running_provider_and_other_work)
{
    using namespace paymaster_rpc::internal;
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet provider_wallet{m_node.chain.get(), "cancel-test", CreateMockableWalletDatabase()};
    ProviderIdentityRecord identity;
    std::string error;
    ProviderMaintenanceRecord record;
    record.operation_id = GetRandHash(); record.plan_id = GetRandHash();
    record.maximum_fee = DGBSatoshis{20000000};
    record.created_at = record.updated_at = 1000;
    ProviderMaintenanceLedger ledger;
    ProviderSettings settings;
    settings.enabled = settings.autostart = true;
    settings.policy_hash = uint256::ONE;
    settings.updated_at = 100;
    {
        LOCK(provider_wallet.cs_wallet);
        provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider_wallet.SetupDescriptorScriptPubKeyMans();
        BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "Cancellation RPC", 100, identity, error));
        const auto destination = provider_wallet.GetNewDestination(OutputType::BECH32M, "funding");
        BOOST_REQUIRE(destination);
        ProviderMaintenanceOutput output;
        output.script_pub_key = GetScriptForDestination(*destination);
        output.dgb_value = DGBSatoshis{20000000};
        record.outputs = {output};
        ledger.records.push_back(record);
        auto signed_work = record;
        signed_work.operation_id = GetRandHash(); signed_work.plan_id = GetRandHash();
        signed_work.transaction_id = GetRandHash(); signed_work.state = ProviderMaintenanceState::BROADCAST;
        const auto signed_destination = provider_wallet.GetNewDestination(OutputType::BECH32M, "signed sibling");
        BOOST_REQUIRE(signed_destination);
        signed_work.outputs.front().script_pub_key = GetScriptForDestination(*signed_destination);
        ledger.records.push_back(signed_work);
        WalletBatch batch{provider_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
        BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
    }
    Manager manager{true};
    BOOST_REQUIRE(manager.StartProvider(provider_wallet.GetName(), identity.provider_id));
    WalletContext context;
    context.chain = m_node.chain.get(); context.args = m_node.args;
    context.wallets.emplace_back(&provider_wallet, [](CWallet*) {});
    context.paymaster = &manager;
    JSONRPCRequest request;
    request.context = &context;
    UniValue options{UniValue::VOBJ}, ids{UniValue::VARR};
    ids.push_back(record.operation_id.GetHex()); options.pushKV("operation_ids", ids);
    request.params = UniValue{UniValue::VARR}; request.params.push_back(options);
    {
        ProviderWorkGuard owner{manager, provider_wallet.GetName(), identity.provider_id};
        BOOST_REQUIRE(owner.Acquired());
        BOOST_CHECK_EXCEPTION(cancelpaymastermaintenance().HandleRequest(request), UniValue,
            [](const UniValue& e) { return e.find_value("message").get_str() == "PAYMASTER_PROVIDER_BUSY"; });
    }
    const auto before = GetMockableDatabase(provider_wallet).m_records;
    const auto preview = cancelpaymastermaintenance().HandleRequest(request);
    BOOST_CHECK(preview.find_value("executed").isFalse());
    BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == before);
    options.pushKV("plan_id", preview.find_value("plan_id")); options.pushKV("execute", true);
    request.params = UniValue{UniValue::VARR}; request.params.push_back(options);
    const auto receipt = cancelpaymastermaintenance().HandleRequest(request);
    BOOST_CHECK(receipt.find_value("executed").isTrue());
    BOOST_CHECK(receipt.find_value("automatic_refill_disabled").isTrue());
    BOOST_CHECK(manager.IsProviderRunning(provider_wallet.GetName(), identity.provider_id));
    {
        LOCK(provider_wallet.cs_wallet);
        WalletBatch batch{provider_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterSettings(settings));
        BOOST_CHECK(settings.enabled && settings.autostart);
        ProviderMaintenanceLedger after;
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(after));
        BOOST_CHECK(after.records.front().state == ProviderMaintenanceState::RELEASED);
        BOOST_CHECK(after.records.back().state == ledger.records.back().state);
        BOOST_CHECK(after.records.back().transaction_id == ledger.records.back().transaction_id);
    }
}

BOOST_AUTO_TEST_CASE(rebalance_saved_targets_preserve_underfilled_categories)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet provider_wallet{m_node.chain.get(), "rebalance-test", CreateMockableWalletDatabase()};
    ProviderIdentityRecord identity;
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    ProviderLiquidityPolicy liquidity;
    liquidity.target_admission_dgb = liquidity.target_operational_dgb = 3;
    liquidity.target_admission_carriers = liquidity.target_operational_carriers = 3;
    liquidity.updated_at = 102;
    std::string error;
    {
        LOCK(provider_wallet.cs_wallet);
        provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider_wallet.SetupDescriptorScriptPubKeyMans();
        BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "Saved target release", 100, identity, error));
        BOOST_REQUIRE(SetPaymasterProviderPolicy(provider_wallet, policy, 101, error));
        BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 102, error));
    }
    WalletContext context;
    Manager manager{true};
    context.chain = m_node.chain.get(); context.args = m_node.args;
    context.wallets.emplace_back(&provider_wallet, [](CWallet*) {});
    context.paymaster = &manager;
    JSONRPCRequest request;
    request.context = &context;
    const auto invoke = [&](const UniValue& options) {
        request.params = UniValue{UniValue::VARR}; request.params.push_back(options);
        return rebalancepaymasterpool().HandleRequest(request);
    };
    // Empty, all underfilled, DGB excess with DD missing, DD excess with DGB
    // missing, and excess in both admission categories with no operating slots.
    for (const auto& counts : {std::vector<int>{0, 0, 0, 0}, {1, 1, 1, 1},
                              {4, 0, 0, 0}, {0, 0, 4, 0}, {4, 0, 4, 0}, {0, 0, 0, 4}}) {
        std::vector<ProviderPoolEntry> entries;
        if (counts[3] > 3) {
            // The largest carrier cannot receive even the first fee cent.
            policy.fee_rate_bps = 50;
            BOOST_REQUIRE(SetPaymasterProviderPolicy(provider_wallet, policy, 103, error));
        }
        {
            LOCK(provider_wallet.cs_wallet);
            const auto destination = provider_wallet.GetNewDestination(OutputType::BECH32M, "pool bookkeeping fixture");
            BOOST_REQUIRE(destination);
            CMutableTransaction funding;
            funding.vin.emplace_back(COutPoint{GetRandHash(), 0});
            for (size_t category = 0; category < counts.size(); ++category) {
                for (int i = 0; i < counts[category]; ++i) {
                    ProviderPoolEntry entry;
                    entry.purpose = category % 2 ? PoolPurpose::OPERATIONAL : PoolPurpose::ADMISSION;
                    entry.asset = category < 2 ? PoolAsset::DGB : PoolAsset::DD_CARRIER;
                    entry.dgb_value = DGBSatoshis{category < 2 ? 20000000 : 0};
                    entry.carrier_value = DDCents{category < 2 ? 0 : 100};
                    if (category == 3 && i == 3) entry.carrier_value = DDCents{MAX_DD_OUTPUT_CENTS};
                    entry.script_pub_key = GetScriptForDestination(*destination);
                    entry.outpoint.n = funding.vout.size();
                    entry.confirmation_height = 1;
                    entry.updated_at = 103;
                    funding.vout.emplace_back(entry.dgb_value.value, entry.script_pub_key);
                    entries.push_back(entry);
                }
            }
            // These are synthetic confirmed pool records for selection tests;
            // no transaction spending them is authorized by this fixture.
            if (!entries.empty()) {
                const auto tx = MakeTransactionRef(funding);
                BOOST_REQUIRE(provider_wallet.AddToWallet(tx, TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
                for (auto& entry : entries) entry.outpoint.hash = tx->GetHash();
                provider_wallet.SetLastBlockProcessed(1, Params().GenesisBlock().GetHash());
            }
            BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.WritePaymasterProviderPool(entries));
        }
        for (bool dgb_only : {true, false}) {
            UniValue options{UniValue::VOBJ};
            for (const auto* key : {"admission_dgb_slots", "operational_dgb_slots", "admission_carrier_slots", "operational_carrier_slots"})
                options.pushKV(key, 3);
            options.pushKV("dgb_only", dgb_only);
            options.pushKV("maximum_fee_satoshis", 1000000);
            // Preserve the explicit unsaved-target contract.
            BOOST_CHECK_EXCEPTION(invoke(options), UniValue, [](const UniValue& e) {
                return e.find_value("message").get_str() == "PAYMASTER_REBALANCE_INCREASE_USE_PREPARE";
            });
            options.pushKV("expected_liquidity_updated_at", 102);
            const auto before = GetMockableDatabase(provider_wallet).m_records;
            const auto preview = invoke(options);
            const int dgb = std::max(0, counts[0] - 3);
            const int dd = dgb_only ? 0 : std::max(0, counts[2] - 3);
            const int full = dgb_only ? 0 : std::max(0, counts[3] - 3);
            BOOST_CHECK_EQUAL(preview.find_value("retired_admission_dgb_slots").getInt<int>(), dgb);
            BOOST_CHECK_EQUAL(preview.find_value("retired_admission_carrier_slots").getInt<int>(), dd);
            BOOST_CHECK_EQUAL(preview.find_value("retired_operational_dgb_slots").getInt<int>(), 0);
            BOOST_CHECK_EQUAL(preview.find_value("retired_operational_carrier_slots").getInt<int>(), full);
            BOOST_CHECK_EQUAL(preview.find_value("retired_dgb_satoshis").getInt<int64_t>(), dgb * 20000000);
            BOOST_CHECK_EQUAL(preview.find_value("retired_carrier_cents").getInt<int64_t>(), dd * 100 + full * MAX_DD_OUTPUT_CENTS);
            BOOST_CHECK_EQUAL(preview.find_value("maximum_total_fee_satoshis").getInt<int64_t>(), (dgb + dd + full) * 1000000);
            BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == before);
            auto stale = options;
            stale.pushKV("expected_liquidity_updated_at", 101);
            BOOST_CHECK_EXCEPTION(invoke(stale), UniValue, [](const UniValue& e) {
                return e.find_value("message").get_str() == "PAYMASTER_LIQUIDITY_POLICY_CHANGED";
            });
            stale = options; stale.pushKV("operational_dgb_slots", 4);
            BOOST_CHECK_EXCEPTION(invoke(stale), UniValue, [](const UniValue& e) {
                return e.find_value("message").get_str() == "PAYMASTER_LIQUIDITY_POLICY_CHANGED";
            });
            if (dgb == 0 && dd == 0 && full == 0) {
                options.pushKV("execute", true);
                options.pushKV("plan_id", preview.find_value("plan_id"));
                BOOST_CHECK(invoke(options).find_value("executed").isFalse());
                BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == before);
            }
        }
        if (!entries.empty()) {
            entries.front().state = PoolEntryState::RESERVED;
            entries.front().reservation_id = GetRandHash();
            {
                LOCK(provider_wallet.cs_wallet);
                BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.WritePaymasterProviderPool(entries));
            }
            UniValue options;
            BOOST_REQUIRE(options.read(R"({"admission_dgb_slots":3,"operational_dgb_slots":3,"admission_carrier_slots":3,"operational_carrier_slots":3,"dgb_only":true,"expected_liquidity_updated_at":102})"));
            BOOST_CHECK_EXCEPTION(invoke(options), UniValue, [](const UniValue& e) {
                return e.find_value("message").get_str() == "PAYMASTER_REBALANCE_ACTIVE_RESERVATIONS";
            });
        }
    }
}

BOOST_AUTO_TEST_CASE(rebalance_saved_targets_do_not_assert_provider_readiness)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet provider_wallet{m_node.chain.get(), "rebalance-retained-target", CreateMockableWalletDatabase()};
    ProviderIdentityRecord identity;
    std::string error;
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.min_payment = DDCents{100}; policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    ProviderLiquidityPolicy liquidity;
    liquidity.target_admission_carriers = 3;
    liquidity.target_operational_carriers = 1;
    liquidity.updated_at = 102;
    {
        LOCK(provider_wallet.cs_wallet);
        provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider_wallet.SetupDescriptorScriptPubKeyMans();
        BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "Retained targets", 100, identity, error));
        BOOST_REQUIRE(SetPaymasterProviderPolicy(provider_wallet, policy, 101, error));
        BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 102, error));
        // Explicitly released last DD slot, stored as RELEASE_SLOT does.
        liquidity.target_operational_carriers = 0;
        BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.WritePaymasterLiquidityPolicy(liquidity));
        BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.WritePaymasterProviderPool({}));
    }
    WalletContext context;
    context.chain = m_node.chain.get(); context.args = m_node.args;
    context.wallets.emplace_back(&provider_wallet, [](CWallet*) {});
    JSONRPCRequest request;
    request.context = &context;
    for (bool sponsored : {false, true}) {
        if (sponsored) {
            policy.funding_models = FUNDING_MODEL_SPONSORED;
            policy.sponsorship_scope = SponsorshipScope::PUBLIC;
            BOOST_REQUIRE(SetPaymasterProviderPolicy(provider_wallet, policy, 103, error));
        }
        UniValue options{UniValue::VOBJ};
        options.pushKV("admission_dgb_slots", liquidity.target_admission_dgb);
        options.pushKV("operational_dgb_slots", liquidity.target_operational_dgb);
        options.pushKV("admission_carrier_slots", liquidity.target_admission_carriers);
        options.pushKV("operational_carrier_slots", liquidity.target_operational_carriers);
        request.params = UniValue{UniValue::VARR}; request.params.push_back(options);
        BOOST_CHECK_EXCEPTION(rebalancepaymasterpool().HandleRequest(request), UniValue, [sponsored](const UniValue& e) {
            return e.find_value("message").get_str() == (sponsored ? "PAYMASTER_SPONSORED_POOL_HAS_CARRIERS" : "PAYMASTER_USER_PAID_REQUIRES_CARRIER_POOL");
        });
        options.pushKV("expected_liquidity_updated_at", 102);
        request.params = UniValue{UniValue::VARR}; request.params.push_back(options);
        const auto before = GetMockableDatabase(provider_wallet).m_records;
        const auto preview = rebalancepaymasterpool().HandleRequest(request);
        BOOST_CHECK(preview.find_value("executed").isFalse());
        BOOST_CHECK_EQUAL(preview.find_value("retired_carrier_cents").getInt<int64_t>(), 0);
        BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == before);
    }
}

BOOST_AUTO_TEST_CASE(capital_release_cancels_initial_funding_before_pool_creation)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Initial funding", 100, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 101, error));
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(!batch.HasPaymasterProviderPool());
    PaymasterCapitalRelease result;
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_DATABASE_READ");

    ProviderMaintenanceRecord record;
    record.kind = ProviderMaintenanceKind::REPLENISH_DGB;
    record.operation_id = GetRandHash();
    record.plan_id = GetRandHash();
    record.maximum_fee = DGBSatoshis{20000000};
    record.created_at = record.updated_at = 1000;
    const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "initial funding");
    BOOST_REQUIRE(destination);
    ProviderMaintenanceOutput output;
    output.purpose = PoolPurpose::OPERATIONAL;
    output.asset = PoolAsset::DGB;
    output.script_pub_key = GetScriptForDestination(*destination);
    output.dgb_value = DGBSatoshis{20000000};
    record.outputs = {output};
    ProviderMaintenanceLedger ledger;
    ledger.records.push_back(record);
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true), error);
    const auto plan = result.plan_id;
    BOOST_CHECK_EQUAL(result.entries, 0U);
    BOOST_CHECK_EQUAL(result.uncreated_maintenance, 1U);
    BOOST_REQUIRE(!batch.HasPaymasterProviderPool());
    BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(m_wallet, true, plan, 2000, result, error, false, true), error);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE_EQUAL(ledger.records.size(), 1U);
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::RELEASED);
    BOOST_CHECK(ledger.records.front().transaction_id.IsNull());
    BOOST_CHECK(m_wallet.mapWallet.empty());
}

BOOST_AUTO_TEST_CASE(capital_release_cancels_only_reviewed_uncreated_funding)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Unfunded retirement", 100, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 101, error));
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({}));
    PaymasterCapitalRelease result;
    // First retirement with no remaining capital, followed by another start
    // which can plan funding but cannot create any transaction.
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error));
    const auto first_plan = result.plan_id;
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, true, first_plan, 2000, result, error));
    ProviderMaintenanceLedger ledger;
    for (auto kind : {ProviderMaintenanceKind::REPLENISH_DGB, ProviderMaintenanceKind::REPLENISH_CARRIER,
                      ProviderMaintenanceKind::PREPARE_DGB, ProviderMaintenanceKind::PREPARE_CARRIER}) {
        ProviderMaintenanceRecord record;
        record.kind = kind;
        record.operation_id = GetRandHash();
        record.plan_id = GetRandHash();
        record.maximum_fee = DGBSatoshis{20000000};
        record.created_at = record.updated_at = 1000;
        if (record.IsPreparation()) {
            record.preparation_authorization = GetRandHash();
            record.preparation_request = GetRandHash();
            record.preparation_error = "PAYMASTER_POOL_WAITING_FUNDS";
        }
        const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "uncreated funding");
        BOOST_REQUIRE(destination);
        ProviderMaintenanceOutput output;
        output.purpose = PoolPurpose::OPERATIONAL;
        output.script_pub_key = GetScriptForDestination(*destination);
        const bool carrier = kind == ProviderMaintenanceKind::REPLENISH_CARRIER || kind == ProviderMaintenanceKind::PREPARE_CARRIER;
        output.asset = carrier ? PoolAsset::DD_CARRIER : PoolAsset::DGB;
        output.dgb_value = DGBSatoshis{carrier ? 0 : 20000000};
        output.carrier_value = DDCents{carrier ? 200 : 0};
        record.outputs = {output};
        ledger.records.push_back(record);
    }
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    auto& db = GetMockableDatabase(m_wallet);
    // A first setup can stop at the funding plan before creating any pool.
    BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Erase(DBKeys::PAYMASTER_PROVIDER_POOL));
    const auto unfunded = db.m_records;
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_DATABASE_READ");
    BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true), error);
    const auto unfunded_plan = result.plan_id;
    BOOST_CHECK_EQUAL(result.entries, 0U);
    BOOST_CHECK_EQUAL(result.uncreated_maintenance, 4U);
    BOOST_CHECK(db.m_records == unfunded);
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({}));
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, unfunded_plan, 2000, result, error, false, true));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
    auto before = db.m_records;
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_OPEN_MAINTENANCE");
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true));
    BOOST_CHECK_EQUAL(result.uncreated_maintenance, 4U);
    BOOST_CHECK_EQUAL(result.entries, 0U);
    BOOST_CHECK(db.m_records == before); // Reviewing or cancelling the dialog writes nothing.
    const auto plan = result.plan_id;
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, plan, 2000, result, error));
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, uint256::ONE, 2000, result, error, false, true));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, true, true));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_RECOVERY_CANNOT_CANCEL_MAINTENANCE");
    BOOST_CHECK(db.m_records == before);

    // Signed, failed and withdrawal work cannot be treated as uncreated funding.
    for (auto state : {ProviderMaintenanceState::BROADCAST, ProviderMaintenanceState::FAILED}) {
        auto changed = ledger;
        changed.records.front().state = state;
        changed.records.front().transaction_id = GetRandHash();
        BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(changed));
        const auto saved = db.m_records;
        BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_OPEN_MAINTENANCE");
        BOOST_CHECK(db.m_records == saved);
    }
    auto withdrawal = ledger;
    auto& record = withdrawal.records.front();
    record.kind = ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS;
    record.source_inputs = {COutPoint{GetRandHash(), 0}};
    record.withdrawal_excess_amount = DDCents{100};
    record.withdrawal_excess_script_pub_key = ledger.records.back().outputs.front().script_pub_key;
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(withdrawal));
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_OPEN_MAINTENANCE");
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));

    // A missing journal txid is insufficient: even a partial wallet output
    // match with a different amount prevents cancellation (lost-reply case).
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{GetRandHash(), 0});
    funding.vout.emplace_back(1, ledger.records.front().outputs.front().script_pub_key);
    const auto tx = MakeTransactionRef(funding);
    auto* wtx = m_wallet.AddToWallet(tx, TxStateInactive{});
    BOOST_REQUIRE(wtx);
    for (bool confirmed : {false, true}) {
        if (confirmed) wtx->m_state = TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0};
        before = db.m_records;
        BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_UNCONFIRMED_MAINTENANCE");
        BOOST_CHECK(db.m_records == before);
    }
    // Remove only the synthetic transaction from this test fixture.
    m_wallet.mapWallet.erase(tx->GetHash());
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true));
    const auto current_plan = result.plan_id;
    before = db.m_records;
    // Fail specifically after the pool write, during the maintenance update.
    db.FailWriteAt(1);
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, current_plan, 2000, result, error, false, true));
    db.ClearFailureInjection();
    BOOST_CHECK(db.m_records == before);
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, true, current_plan, 2000, result, error, false, true));
    BOOST_CHECK_EQUAL(result.uncreated_maintenance, 4U);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK_EQUAL(ledger.records.size(), 4U);
    for (const auto& released : ledger.records) {
        BOOST_CHECK(released.state == ProviderMaintenanceState::RELEASED);
        BOOST_CHECK(released.transaction_id.IsNull());
        BOOST_CHECK(released.preparation_error.empty());
    }
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, result, error, false, true));
    BOOST_CHECK_EQUAL(result.uncreated_maintenance, 0U);
    BOOST_CHECK(m_wallet.mapWallet.empty());
}

BOOST_AUTO_TEST_CASE(capital_release_records_legacy_ordinary_change_atomically)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    m_wallet.SetLastBlockProcessed(1, Params().GenesisBlock().GetHash());
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Legacy change", 100, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.fee_rate_bps = 0;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{10000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 101, error));

    // Simulate the old disposition gap for an already confirmed payment.
    // The operator owns the change and never assigned it to a new slot.
    CMutableTransaction payment;
    payment.SetDigiDollarType(::DD_TX_TRANSFER);
    payment.vin.emplace_back(COutPoint{uint256S("a5"), 0});
    payment.vout.emplace_back(0, identity.identity_script);
    payment.vout.emplace_back(10000000, identity.identity_script);
    payment.vout.emplace_back(0, CScript{} << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
        << CScriptNum(::DD_TX_TRANSFER) << CScriptNum(100));
    const auto tx = MakeTransactionRef(payment);
    BOOST_REQUIRE(m_wallet.AddToWallet(tx, TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
    const COutPoint change{tx->GetHash(), 1};
    ProviderCommitRecord commit;
    commit.commit_key = uint256S("c1");
    commit.provider_id = identity.provider_id;
    commit.quote_id = uint256S("c2");
    commit.template_commitment = uint256S("c3");
    commit.final_txid = tx->GetHash();
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << *tx;
    const auto bytes = MakeUCharSpan(stream);
    commit.final_transaction.assign(bytes.begin(), bytes.end());
    commit.raw_transaction_hash = Hash(commit.final_transaction);
    commit.provider_inputs = {payment.vin.front().prevout};
    commit.committed_at = 110;
    commit.retry_until = 210;
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({}));
    BOOST_REQUIRE(batch.WritePaymasterProviderCommit(commit));

    auto& database = GetMockableDatabase(m_wallet);
    const auto before = database.m_records;
    std::vector<ProviderPoolEntry> ordinary;
    // At the lower cap the exact-fee change is a slot. Its absence from a
    // pool snapshot alone cannot authorize an implicit release.
    BOOST_REQUIRE(CollectOrdinaryProviderChange(m_wallet, batch, commit, *tx, {}, policy.maximum_network_fee, ordinary, error));
    BOOST_CHECK(ordinary.empty());
    BOOST_REQUIRE(CollectOrdinaryProviderChange(m_wallet, batch, commit, *tx, {}, DGBSatoshis{20000000}, ordinary, error));
    BOOST_REQUIRE_EQUAL(ordinary.size(), 1U);
    BOOST_CHECK(ordinary.front().outpoint == change);
    BOOST_CHECK(ordinary.front().state == PoolEntryState::RELEASED);
    PaymasterCapitalRelease plan;
    BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error), error);
    const auto reviewed = plan.plan_id;
    BOOST_CHECK_EQUAL(plan.entries, 0U);
    BOOST_CHECK_EQUAL(plan.dgb_satoshis, 0);
    BOOST_CHECK(database.m_records == before);
    database.FailWriteAt(1);
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, reviewed, 2000, plan, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before);
    ProviderPoolEntry disposition;
    BOOST_CHECK(batch.ReadPaymasterPoolHistoryWithStatus(change, disposition) == DatabaseReadStatus::NOT_FOUND);
    BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(m_wallet, true, reviewed, 2000, plan, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterPoolHistoryWithStatus(change, disposition) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(disposition.state == PoolEntryState::RELEASED);
    BOOST_CHECK(disposition.origin_commit_key == commit.commit_key);
    BOOST_CHECK_EQUAL(disposition.dgb_value.value, 10000000);
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, change));
    BOOST_CHECK(batch.ReadPaymasterPoolHistoryWithStatus(COutPoint{tx->GetHash(), 0}, disposition) == DatabaseReadStatus::NOT_FOUND);
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error));
    BOOST_CHECK(plan.plan_id != reviewed);
    BOOST_CHECK_EQUAL(plan.entries, 0U);
}

BOOST_AUTO_TEST_CASE(capital_release_is_reviewed_atomic_and_fail_closed)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Release test", 100, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.sponsorship_scope = SponsorshipScope::PUBLIC;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 101, error));
    ProviderLiquidityPolicy liquidity;
    liquidity.updated_at = 102;
    BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(m_wallet, liquidity, 102, error));
    const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "capital release");
    BOOST_REQUIRE(destination);
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256S("ba"), 0});
    funding.vout.emplace_back(20000000, GetScriptForDestination(*destination));
    const auto tx = MakeTransactionRef(funding);
    const TxStateConfirmed confirmed{Params().GenesisBlock().GetHash(), 1, 0};
    auto* wtx = m_wallet.AddToWallet(tx, confirmed);
    BOOST_REQUIRE(wtx);
    m_wallet.SetLastBlockProcessed(1, Params().GenesisBlock().GetHash());
    ProviderPoolEntry entry;
    entry.outpoint = COutPoint{tx->GetHash(), 0};
    entry.purpose = PoolPurpose::OPERATIONAL;
    entry.asset = PoolAsset::DGB;
    entry.script_pub_key = funding.vout[0].scriptPubKey;
    entry.dgb_value = DGBSatoshis{20000000};
    entry.confirmation_height = 1;
    entry.updated_at = 103;
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({entry}));
    auto& db = GetMockableDatabase(m_wallet);
    auto original = db.m_records;
    PaymasterCapitalRelease plan;
    BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error), error);
    BOOST_CHECK(db.m_records == original); // Preview writes no authorization.
    BOOST_CHECK_EQUAL(plan.entries, 1U);
    BOOST_CHECK_EQUAL(plan.dgb_satoshis, 20000000);
    const auto plan_id = plan.plan_id;
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, uint256::ONE, 2000, plan, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
    BOOST_CHECK(db.m_records == original);
    for (auto state : {PoolEntryState::RESERVED, PoolEntryState::PENDING_SUCCESSOR,
                       PoolEntryState::COMMITTED, PoolEntryState::INVALIDATED}) {
        auto blocked = entry;
        blocked.state = state;
        if (state != PoolEntryState::INVALIDATED) blocked.reservation_id = uint256S("bc");
        if (state == PoolEntryState::PENDING_SUCCESSOR) blocked.origin_commit_key = blocked.reservation_id;
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({blocked}));
        const auto before = db.m_records;
        BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, plan_id, 2000, plan, error));
        BOOST_CHECK(db.m_records == before);
    }
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({entry}));
    original = db.m_records; // Legitimate mutations advance the checkpoint.
    wtx->m_state = TxStateInactive{};
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, plan_id, 2000, plan, error));
    BOOST_CHECK(db.m_records == original);
    wtx->m_state = confirmed;
    BOOST_REQUIRE(m_wallet.LockCoin(entry.outpoint));
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_COIN_MANUALLY_LOCKED");
    m_wallet.UnlockCoin(entry.outpoint);
    InputReservation reservation;
    reservation.outpoint = entry.outpoint;
    reservation.request_id = "550e8400-e29b-41d4-a716-446655440098";
    reservation.session_id = uint256S("bd");
    reservation.role = ReservationRole::PROVIDER_DGB;
    reservation.created_at = 100;
    BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_INPUT_RESERVED_OR_UNREADABLE");
    BOOST_REQUIRE(batch.ErasePaymasterReservation(entry.outpoint));
    ProviderSettings settings;
    BOOST_REQUIRE(batch.ReadPaymasterSettings(settings));
    settings.autostart = true;
    BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_REQUIRES_PERSISTENT_STOP");
    settings.autostart = false;
    settings.enabled = true;
    BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error));
    settings.enabled = false;
    BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
    original = db.m_records;
    db.FailWriteAt(0);
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, plan_id, 2000, plan, error));
    db.ClearFailureInjection();
    BOOST_CHECK(db.m_records == original);
    BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(m_wallet, true, plan_id, 2000, plan, error), error);
    BOOST_CHECK(!IsPaymasterInputReserved(m_wallet, entry.outpoint));
    BOOST_REQUIRE(batch.ReadPaymasterLiquidityPolicy(liquidity));
    BOOST_CHECK(!liquidity.automatic_replenishment);
    BOOST_CHECK(!liquidity.paid_maintenance_approved);
    BOOST_CHECK_EQUAL(m_wallet.mapWallet.size(), 1U); // No transaction was made.
    BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, plan_id, 2000, plan, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
    BOOST_REQUIRE(ReleasePaymasterCapital(m_wallet, false, {}, 2000, plan, error));
    BOOST_CHECK_EQUAL(plan.entries, 0U);
    const auto released = db.m_records;
    const auto empty_plan = plan.plan_id;
    {
        PaymasterFinalCommitFailure failure{db};
        BOOST_CHECK(!ReleasePaymasterCapital(m_wallet, true, empty_plan, 2000, plan, error));
        BOOST_REQUIRE(failure.Armed());
    }
    BOOST_REQUIRE(db.m_records.count(PaymasterCheckpointIntentKey()));
    BOOST_CHECK(WithoutPaymasterCheckpointIntent(db.m_records) == released);
    // An external-ahead commit failure never permits a blind fresh retry.
    BOOST_CHECK(!CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error));
}

BOOST_AUTO_TEST_CASE(checkpoint_readers_do_not_block_atomic_replacement)
{
    SyncWithValidationInterfaceQueue();
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Checkpoint reader", 100, identity, error));
    // Use a separate immutable database image for the reader. Concurrent
    // access to one MockableDatabase's row map would itself be a data race.
    auto snapshot = DuplicateMockDatabase(m_wallet.GetDatabase());
    std::atomic<bool> stop{false};
    std::atomic<size_t> reads{0};
    std::array<std::promise<bool>, 4> started;
    std::array<std::future<void>, 4> readers;
    bool initially_current{true};
    for (size_t index = 0; index < readers.size(); ++index) {
        auto initial = started[index].get_future();
        readers[index] = std::async(std::launch::async, [&, index] {
            std::string read_error;
            started[index].set_value(CheckPaymasterCheckpoint(*snapshot, read_error));
            do {
                CheckPaymasterCheckpoint(*snapshot, read_error);
                ++reads;
            } while (!stop);
        });
        initially_current &= initial.get();
    }
    bool written{true};
    for (int index = 0; index < 256 && written; ++index) {
        written = WalletBatch{m_wallet.GetDatabase()}.WritePaymasterIdentity(identity, /*overwrite=*/true);
    }
    stop = true;
    for (auto& reader : readers) reader.get();
    BOOST_CHECK(initially_current);
    BOOST_CHECK(reads > 0);
    BOOST_CHECK(written);
    BOOST_CHECK_MESSAGE(CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error), error);
    // Reading an old image cannot advance or roll back the live checkpoint.
    if (written) {
        BOOST_CHECK(!CheckPaymasterCheckpoint(*snapshot, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
    }
}

BOOST_AUTO_TEST_CASE(checkpoint_independent_identities_progress_while_another_write_is_paused)
{
    SyncWithValidationInterfaceQueue();
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    CWallet other{m_node.chain.get(), "independent-checkpoint", CreateMockableWalletDatabase()};
    LOCK(other.cs_wallet);
    other.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    other.SetupDescriptorScriptPubKeyMans();
    ProviderIdentityRecord first_identity, second_identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "first", 100, first_identity, error));
    BOOST_REQUIRE(CreatePaymasterIdentity(other, "second", 100, second_identity, error));
    auto& database = GetMockableDatabase(m_wallet);
    DataStream checkpoint_key;
    checkpoint_key << std::string{"pmcheckpoint"};
    std::promise<void> entered, release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future();
    bool paused{false};
    database.m_on_write = [&](Span<const std::byte> key) {
        if (!paused && key.size() == checkpoint_key.size() &&
            std::equal(key.begin(), key.end(), checkpoint_key.begin())) {
            paused = true;
            entered.set_value();
            release_future.wait();
        }
    };
    auto first = std::async(std::launch::async, [&] {
        return WalletBatch{database}.WritePaymasterIdentity(first_identity, /*overwrite=*/true);
    });
    const bool reached = entered_future.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
    auto second = std::async(std::launch::async, [&] {
        return WalletBatch{other.GetDatabase()}.WritePaymasterIdentity(second_identity, /*overwrite=*/true);
    });
    const bool independent = second.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
    // Release before assertions/future destruction, including failure paths.
    release.set_value();
    const bool first_ok = first.get();
    const bool second_ok = second.get();
    database.m_on_write = {};
    BOOST_CHECK(reached);
    BOOST_CHECK(independent);
    BOOST_CHECK(first_ok);
    BOOST_CHECK(second_ok);
    BOOST_CHECK(CheckPaymasterCheckpoint(database, error));
    BOOST_CHECK(CheckPaymasterCheckpoint(other.GetDatabase(), error));
}

BOOST_AUTO_TEST_CASE(capital_recovery_release_is_atomic_and_retires_identity)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    // Success, write failure/retry, commit failure, a real reservation,
    // interrupted native spending, and a concurrently advanced original copy.
    for (int scenario = 0; scenario < 6; ++scenario) {
        CWallet wallet{m_node.chain.get(), "recovery-capital-" + std::to_string(scenario), CreateMockableWalletDatabase()};
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Recovered capital", 100, identity, error));
        ProviderPolicy policy;
        policy.funding_models = FUNDING_MODEL_SPONSORED;
        policy.sponsorship_scope = SponsorshipScope::PUBLIC;
        policy.min_payment = DDCents{100};
        policy.max_payment = DDCents{100000};
        policy.maximum_network_fee = DGBSatoshis{20000000};
        BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 101, error));
        ProviderLiquidityPolicy liquidity;
        liquidity.updated_at = 102;
        BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 102, error));
        const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "capital recovery");
        BOOST_REQUIRE(destination);
        CMutableTransaction funding;
        funding.vin.emplace_back(COutPoint{uint256S("ea"), 0});
        funding.vout.emplace_back(20000000, GetScriptForDestination(*destination));
        const auto tx = MakeTransactionRef(funding);
        BOOST_REQUIRE(wallet.AddToWallet(tx, TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
        wallet.SetLastBlockProcessed(1, Params().GenesisBlock().GetHash());
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{tx->GetHash(), 0};
        entry.purpose = PoolPurpose::OPERATIONAL;
        entry.asset = PoolAsset::DGB;
        entry.script_pub_key = funding.vout[0].scriptPubKey;
        entry.dgb_value = DGBSatoshis{20000000};
        entry.confirmation_height = 1;
        entry.updated_at = 103;
        WalletBatch batch{wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({entry}));
        if (scenario == 3) {
            InputReservation reservation;
            reservation.outpoint = entry.outpoint;
            reservation.request_id = "550e8400-e29b-41d4-a716-446655440097";
            reservation.session_id = uint256S("eb");
            reservation.role = ReservationRole::PROVIDER_DGB;
            reservation.created_at = 100;
            BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));
        }
        if (scenario == 4) {
            PaymasterCheckpointOperation interrupted{wallet};
            BOOST_REQUIRE(interrupted.Begin(error));
        }
        auto& database = GetMockableDatabase(wallet);
        CWallet original{m_node.chain.get(), "original-recovery-copy", std::make_unique<MockableDatabase>(database.m_records)};
        bool guarded{false};
        BOOST_REQUIRE(MarkPaymasterProviderRestored(database, guarded, error));
        BOOST_REQUIRE(guarded);
        const auto before = database.m_records;
        PaymasterCapitalRelease preview;
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
        if (scenario == 3 || scenario == 4) {
            BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true));
            BOOST_CHECK_EQUAL(error, scenario == 3 ? "PAYMASTER_CAPITAL_INPUT_RESERVED_OR_UNREADABLE" : "PAYMASTER_PROVIDER_CHECKPOINT_INCOMPLETE_OPERATION");
            BOOST_CHECK(database.m_records == before);
            continue;
        }
        BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true), error);
        BOOST_CHECK(preview.recovery_release);
        BOOST_CHECK_EQUAL(preview.entries, 1U);
        BOOST_CHECK_EQUAL(preview.dgb_satoshis, 20000000);
        BOOST_CHECK(database.m_records == before);
        const auto plan = preview.plan_id;
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, uint256::ONE, 2000, preview, error, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
        if (scenario == 5) {
            ProviderSettings changed;
            BOOST_REQUIRE(WalletBatch{original.GetDatabase()}.ReadPaymasterSettings(changed));
            ++changed.updated_at;
            BOOST_REQUIRE(WalletBatch{original.GetDatabase()}.WritePaymasterSettings(changed));
            BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
            BOOST_CHECK(database.m_records == before);
            continue;
        }
        if (scenario == 1 || scenario == 2) {
            std::optional<PaymasterFinalCommitFailure> commit_failure;
            if (scenario == 1) database.FailWriteAt(1); // after the retirement record, before pool update
            else commit_failure.emplace(database);
            BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true));
            if (commit_failure) BOOST_REQUIRE(commit_failure->Armed());
            commit_failure.reset();
            database.ClearFailureInjection();
            if (scenario == 1) BOOST_CHECK(database.m_records == before);
            else {
                BOOST_REQUIRE(database.m_records.count(PaymasterCheckpointIntentKey()));
                BOOST_CHECK(WithoutPaymasterCheckpointIntent(database.m_records) == before);
            }
            if (scenario == 2) {
                BOOST_CHECK(!CheckPaymasterCheckpoint(original.GetDatabase(), error));
                BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true));
                BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
                continue;
            }
        }
        BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true), error);
        BOOST_CHECK(!IsPaymasterInputReserved(wallet, entry.outpoint));
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
        BOOST_CHECK(!CheckPaymasterCheckpoint(original.GetDatabase(), error));
        BOOST_CHECK(!CheckPaymasterProviderRestoreGuard(wallet, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
        BOOST_REQUIRE(ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true));
        BOOST_CHECK_EQUAL(preview.entries, 0U);
    }
}

BOOST_AUTO_TEST_CASE(lost_checkpoint_recovery_releases_capital_and_retires_identity)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    // A missing, unreadable or older file permits the reviewed release. A
    // current or newer file, or an unfinished operation, refuses it.
    enum : int { MISSING, UNREADABLE, OLDER, CURRENT, AHEAD, INCOMPLETE, SCENARIOS };
    for (int scenario = 0; scenario < SCENARIOS; ++scenario) {
        CWallet wallet{m_node.chain.get(), "lost-checkpoint-" + std::to_string(scenario), CreateMockableWalletDatabase()};
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Lost checkpoint", 100, identity, error));
        ProviderPolicy policy;
        policy.funding_models = FUNDING_MODEL_SPONSORED;
        policy.sponsorship_scope = SponsorshipScope::PUBLIC;
        policy.min_payment = DDCents{100};
        policy.max_payment = DDCents{100000};
        policy.maximum_network_fee = DGBSatoshis{20000000};
        BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 101, error));
        ProviderLiquidityPolicy liquidity;
        liquidity.updated_at = 102;
        BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 102, error));
        const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "lost checkpoint");
        BOOST_REQUIRE(destination);
        CMutableTransaction funding;
        funding.vin.emplace_back(COutPoint{uint256S("ec"), 0});
        funding.vout.emplace_back(20000000, GetScriptForDestination(*destination));
        const auto tx = MakeTransactionRef(funding);
        BOOST_REQUIRE(wallet.AddToWallet(tx, TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
        wallet.SetLastBlockProcessed(1, Params().GenesisBlock().GetHash());
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{tx->GetHash(), 0};
        entry.purpose = PoolPurpose::OPERATIONAL;
        entry.asset = PoolAsset::DGB;
        entry.script_pub_key = funding.vout[0].scriptPubKey;
        entry.dgb_value = DGBSatoshis{20000000};
        entry.confirmation_height = 1;
        entry.updated_at = 103;
        WalletBatch batch{wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({entry}));
        auto& database = GetMockableDatabase(wallet);
        const auto path = PaymasterCheckpointPath(Params().GenesisBlock().GetHash(), identity.provider_id);
        const auto saved = ReadBinaryFile(path);
        BOOST_REQUIRE(saved.first);
        CWallet original{m_node.chain.get(), "original-lost-copy", std::make_unique<MockableDatabase>(database.m_records)};
        if (scenario == INCOMPLETE) {
            PaymasterCheckpointOperation interrupted{wallet};
            BOOST_REQUIRE(interrupted.Begin(error));
        }
        if (scenario == OLDER) {
            // The wallet moves on; the file returns to an earlier generation.
            ProviderSettings settings;
            BOOST_REQUIRE(batch.ReadPaymasterSettings(settings));
            ++settings.updated_at;
            BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
            BOOST_REQUIRE(WriteBinaryFile(path, saved.second));
        }
        if (scenario == AHEAD) {
            ProviderSettings settings;
            BOOST_REQUIRE(WalletBatch{original.GetDatabase()}.ReadPaymasterSettings(settings));
            ++settings.updated_at;
            BOOST_REQUIRE(WalletBatch{original.GetDatabase()}.WritePaymasterSettings(settings));
        }
        if (scenario == UNREADABLE) {
            bool guarded{false};
            BOOST_REQUIRE(MarkPaymasterProviderRestored(database, guarded, error));
            BOOST_REQUIRE(guarded);
            BOOST_REQUIRE(WriteBinaryFile(path, saved.second + std::string(1, '\0')));
        }
        if (scenario == MISSING || scenario == INCOMPLETE) BOOST_REQUIRE(fs::remove(path));
        const auto external = ReadBinaryFile(path);
        const auto before = database.m_records;
        PaymasterCapitalRelease preview;
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, false, false, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_LOST_CHECKPOINT_REQUIRES_RECOVERY");
        if (scenario == CURRENT || scenario == AHEAD || scenario == INCOMPLETE) {
            BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true, false, true));
            BOOST_CHECK_EQUAL(error, scenario == CURRENT ? "PAYMASTER_PROVIDER_CHECKPOINT_CURRENT" :
                scenario == AHEAD ? "PAYMASTER_PROVIDER_CHECKPOINT_AHEAD" : "PAYMASTER_PROVIDER_CHECKPOINT_INCOMPLETE_OPERATION");
            BOOST_CHECK(database.m_records == before);
            BOOST_CHECK(ReadBinaryFile(path) == external);
            if (scenario == AHEAD) {
                // A newer file that appears after the review refuses execution
                // at its recheck, before any transaction begins.
                BOOST_REQUIRE(fs::remove(path));
                BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true, false, true), error);
                const auto plan = preview.plan_id;
                BOOST_REQUIRE(WriteBinaryFile(path, external.second));
                BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true, false, true));
                BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_AHEAD");
                BOOST_CHECK(database.m_records == before);
                BOOST_CHECK(ReadBinaryFile(path) == external);
            }
            continue;
        }
        // Neither ordinary nor checkpointed recovery release is available.
        BOOST_CHECK(!CheckPaymasterCheckpoint(database, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error));
        BOOST_CHECK_EQUAL(error, scenario == UNREADABLE ? "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED" : "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true));
        BOOST_CHECK_EQUAL(error, scenario == UNREADABLE ? "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED" : "PAYMASTER_CAPITAL_RECOVERY_REQUIRES_RESTORED_WALLET");
        BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true, false, true), error);
        BOOST_CHECK(preview.recovery_release);
        BOOST_CHECK(preview.checkpoint_lost);
        BOOST_CHECK_EQUAL(preview.entries, 1U);
        BOOST_CHECK_EQUAL(preview.dgb_satoshis, 20000000);
        BOOST_CHECK(database.m_records == before);
        const auto plan = preview.plan_id;
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, uint256::ONE, 2000, preview, error, true, false, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
        if (scenario == MISSING) {
            // Each failure leaves no guard, no retirement and no file; a retry
            // also shows the in-process checkpoint ownership was released.
            for (int failure = 0; failure < 3; ++failure) {
                if (failure == 0) database.FailWriteAt(1); // the retired wallet copy, after the guard
                if (failure == 1) database.FailWriteAt(2); // the pool update after the retirement
                if (failure == 2) database.FailCommit();
                BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true, false, true));
                BOOST_CHECK_EQUAL(error, failure == 0 ? "PAYMASTER_CAPITAL_RECOVERY_CHECKPOINT_CHANGED" :
                    failure == 1 ? "PAYMASTER_DATABASE_WRITE" : "PAYMASTER_DATABASE_COMMIT");
                database.ClearFailureInjection();
                BOOST_CHECK(database.m_records == before);
                BOOST_CHECK(!fs::exists(path));
            }
        }
        BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true, false, true), error);
        BOOST_CHECK(preview.checkpoint_lost);
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
        // The file is never created, repaired or advanced.
        BOOST_CHECK(ReadBinaryFile(path) == external);
        std::vector<ProviderPoolEntry> pool;
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
        BOOST_REQUIRE_EQUAL(pool.size(), 1U);
        BOOST_CHECK(pool[0].state == PoolEntryState::RELEASED);
        BOOST_CHECK(!CheckPaymasterProviderRestoreGuard(wallet, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED");
        BOOST_CHECK(!CheckPaymasterCheckpoint(database, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_RETIRED");
        BOOST_CHECK(!AdoptPaymasterBackup(wallet, false, {}, 2000, preview, error));
        BOOST_CHECK(!ReleasePaymasterCapital(wallet, true, plan, 2000, preview, error, true, false, true));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_PLAN_CHANGED");
        BOOST_REQUIRE_MESSAGE(ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true, false, true), error);
        BOOST_CHECK_EQUAL(preview.entries, 0U);
        // Returning the earlier file cannot reopen the retired wallet copy.
        BOOST_REQUIRE(WriteBinaryFile(path, saved.second));
        BOOST_CHECK(!CheckPaymasterCheckpoint(database, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_RETIRED");
        BOOST_CHECK(!AdoptPaymasterBackup(wallet, false, {}, 2000, preview, error));
        // Documented limit: this mode does not fence other copies. An
        // unguarded copy whose matching file returns stays usable.
        if (scenario == MISSING) BOOST_CHECK_MESSAGE(CheckPaymasterCheckpoint(original.GetDatabase(), error), error);
    }
}

BOOST_AUTO_TEST_CASE(current_backup_adoption_is_atomic_and_fences_old_copies)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    // Success, write failure/retry, commit failure, a real reservation,
    // interrupted native spending, and a concurrently advanced original copy.
    for (int scenario = 0; scenario < 10; ++scenario) {
        CWallet wallet{m_node.chain.get(), "adoption-current-" + std::to_string(scenario), CreateMockableWalletDatabase()};
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Recovered capital", 100, identity, error));
        ProviderPolicy policy;
        policy.funding_models = FUNDING_MODEL_SPONSORED;
        policy.sponsorship_scope = SponsorshipScope::PUBLIC;
        policy.min_payment = DDCents{100};
        policy.max_payment = DDCents{100000};
        policy.maximum_network_fee = DGBSatoshis{20000000};
        BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 101, error));
        ProviderLiquidityPolicy liquidity;
        liquidity.updated_at = 102;
        BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 102, error));
        const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "capital recovery");
        BOOST_REQUIRE(destination);
        CMutableTransaction funding;
        funding.vin.emplace_back(COutPoint{uint256S("ea"), 0});
        funding.vout.emplace_back(20000000, GetScriptForDestination(*destination));
        const auto tx = MakeTransactionRef(funding);
        BOOST_REQUIRE(wallet.AddToWallet(tx, TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
        wallet.SetLastBlockProcessed(1, Params().GenesisBlock().GetHash());
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{tx->GetHash(), 0};
        entry.purpose = PoolPurpose::OPERATIONAL;
        entry.asset = PoolAsset::DGB;
        entry.script_pub_key = funding.vout[0].scriptPubKey;
        entry.dgb_value = DGBSatoshis{20000000};
        entry.confirmation_height = 1;
        entry.updated_at = 103;
        WalletBatch batch{wallet.GetDatabase()};
        BOOST_REQUIRE(batch.WritePaymasterProviderPool({entry}));
        ProviderBudgetLedger spent_budget;
        spent_budget.recipient_bucket_secret = uint256S("ac");
        spent_budget.accounting_time_high_water = 2000;
        ProviderBudgetReservation spent;
        spent.commit_key = uint256S("ad");
        spent.recipient_bucket = uint256S("ae");
        spent.netgroup_bucket = uint256S("af");
        spent.network_fee = DGBSatoshis{10000000};
        spent.reserved_at = spent.updated_at = 103;
        spent.state = scenario == 7 ? BudgetReservationState::RESERVED : BudgetReservationState::SPENT;
        spent_budget.reservations.push_back(spent);
        BOOST_REQUIRE(batch.WritePaymasterProviderBudgetLedger(spent_budget));
        ProviderSafetyPolicy safety;
        safety.updated_at = 103;
        safety.public_sponsored.maximum_network_fee_per_transaction = DGBSatoshis{20000000};
        safety.public_sponsored.maximum_reserved_network_fee = DGBSatoshis{40000000};
        safety.public_sponsored.maximum_network_fee_per_hour = DGBSatoshis{100000000};
        safety.public_sponsored.maximum_network_fee_per_day = DGBSatoshis{200000000};
        safety.public_sponsored.maximum_completed_per_hour = 5;
        safety.public_sponsored.maximum_completed_per_day = 25;
        safety.maximum_active_quotes_total = 16;
        safety.maximum_active_quotes_per_netgroup = 2;
        safety.maximum_active_quotes_per_recipient = 2;
        safety.maximum_quote_requests_per_netgroup_per_minute = 10;
        BOOST_REQUIRE(batch.WritePaymasterProviderSafetyPolicy(safety));
        if (scenario == 3) {
            InputReservation reservation;
            reservation.outpoint = entry.outpoint;
            reservation.request_id = "550e8400-e29b-41d4-a716-446655440097";
            reservation.session_id = uint256S("eb");
            reservation.role = ReservationRole::PROVIDER_DGB;
            reservation.created_at = 100;
            BOOST_REQUIRE(batch.WritePaymasterReservation(reservation));
        }
        if (scenario == 4) {
            PaymasterCheckpointOperation interrupted{wallet};
            BOOST_REQUIRE(interrupted.Begin(error));
        }
        auto& database = GetMockableDatabase(wallet);
        CWallet original{m_node.chain.get(), "original-adoption-copy", std::make_unique<MockableDatabase>(database.m_records)};
        bool guarded{false};
        BOOST_REQUIRE(MarkPaymasterProviderRestored(database, guarded, error));
        BOOST_REQUIRE(guarded);
        if (scenario == 6) {
            uint256 revision;
            BOOST_REQUIRE(CheckPaymasterCapitalRecoveryCheckpoint(database, revision, error));
            BOOST_REQUIRE(batch.TxnBegin());
            BOOST_REQUIRE(batch.RetirePaymasterCheckpoint(revision));
            BOOST_REQUIRE(batch.TxnCommit());
        }
        if (scenario == 8) {
            // Matching generation does not authorize resetting missing budgets.
            BOOST_REQUIRE(database.MakeBatch()->Erase(DBKeys::PAYMASTER_PROVIDER_BUDGET));
        }
        if (scenario == 9) {
            BOOST_REQUIRE(database.MakeBatch()->Erase(std::string{"pmmaintenance"}));
        }
        const auto before = database.m_records;
        PaymasterCapitalRelease preview;
        if (scenario == 9) {
            BOOST_CHECK(!ReleasePaymasterCapital(wallet, false, {}, 2000, preview, error, true));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_DATABASE_READ");
            BOOST_CHECK(!AdoptPaymasterBackup(wallet, false, {}, 2000, preview, error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_DATABASE_READ");
            BOOST_CHECK(database.m_records == before);
            BOOST_CHECK(!CheckPaymasterProviderRestoreGuard(wallet, error));
            continue;
        }
        if (scenario == 3 || scenario == 4 || scenario == 6 || scenario == 7 || scenario == 8) {
            BOOST_CHECK(!AdoptPaymasterBackup(wallet, false, {}, 2000, preview, error));
            BOOST_CHECK_EQUAL(error, scenario == 3 ? "PAYMASTER_CAPITAL_INPUT_RESERVED_OR_UNREADABLE" :
                scenario == 4 ? "PAYMASTER_PROVIDER_CHECKPOINT_INCOMPLETE_OPERATION" :
                scenario == 6 ? "PAYMASTER_PROVIDER_CHECKPOINT_RETIRED" :
                scenario == 7 ? "PAYMASTER_CAPITAL_RESERVED" : "PAYMASTER_BACKUP_INCOMPLETE_RECORDS");
            BOOST_CHECK(database.m_records == before);
            continue;
        }
        BOOST_REQUIRE_MESSAGE(AdoptPaymasterBackup(wallet, false, {}, 2000, preview, error), error);
        BOOST_CHECK(!preview.recovery_release);
        BOOST_CHECK_EQUAL(preview.entries, 1U);
        BOOST_CHECK_EQUAL(preview.dgb_satoshis, 20000000);
        BOOST_CHECK(database.m_records == before);
        const auto plan = preview.plan_id;
        PaymasterCapitalRelease release_preview;
        BOOST_REQUIRE(ReleasePaymasterCapital(wallet, false, {}, 2000, release_preview, error, true));
        BOOST_CHECK(!AdoptPaymasterBackup(wallet, true, release_preview.plan_id, 2000, preview, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_BACKUP_PLAN_CHANGED");
        BOOST_CHECK(!AdoptPaymasterBackup(wallet, true, uint256::ONE, 2000, preview, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_BACKUP_PLAN_CHANGED");
        if (scenario == 5) {
            ProviderSettings changed;
            BOOST_REQUIRE(WalletBatch{original.GetDatabase()}.ReadPaymasterSettings(changed));
            ++changed.updated_at;
            BOOST_REQUIRE(WalletBatch{original.GetDatabase()}.WritePaymasterSettings(changed));
            BOOST_CHECK(!AdoptPaymasterBackup(wallet, true, plan, 2000, preview, error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
            BOOST_CHECK(database.m_records == before);
            continue;
        }
        if (scenario == 1 || scenario == 2) {
            std::optional<PaymasterFinalCommitFailure> commit_failure;
            if (scenario == 1) database.FailWriteAt(0); // checkpoint update before guard removal
            else commit_failure.emplace(database);
            BOOST_CHECK(!AdoptPaymasterBackup(wallet, true, plan, 2000, preview, error));
            if (commit_failure) BOOST_REQUIRE(commit_failure->Armed());
            commit_failure.reset();
            database.ClearFailureInjection();
            if (scenario == 1) BOOST_CHECK(database.m_records == before);
            else {
                BOOST_REQUIRE(database.m_records.count(PaymasterCheckpointIntentKey()));
                BOOST_CHECK(WithoutPaymasterCheckpointIntent(database.m_records) == before);
            }
            if (scenario == 2) {
                BOOST_CHECK(!CheckPaymasterCheckpoint(original.GetDatabase(), error));
                BOOST_CHECK(!AdoptPaymasterBackup(wallet, false, {}, 2000, preview, error));
                BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
                continue;
            }
        }
        BOOST_REQUIRE_MESSAGE(AdoptPaymasterBackup(wallet, true, plan, 2000, preview, error), error);
        BOOST_CHECK(IsPaymasterInputReserved(wallet, entry.outpoint));
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
        BOOST_CHECK(!CheckPaymasterCheckpoint(original.GetDatabase(), error));
        BOOST_CHECK(CheckPaymasterProviderRestoreGuard(wallet, error));
        ProviderSettings retained;
        BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.ReadPaymasterSettings(retained));
        BOOST_CHECK(!retained.enabled);
        BOOST_CHECK(!retained.autostart);
        ProviderBudgetLedger retained_budget;
        BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.ReadPaymasterProviderBudgetLedger(retained_budget));
        BOOST_CHECK((HashWriter{} << retained_budget).GetHash() == (HashWriter{} << spent_budget).GetHash());
        std::vector<ProviderPoolEntry> retained_pool;
        BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.ReadPaymasterProviderPool(retained_pool));
        BOOST_REQUIRE_EQUAL(retained_pool.size(), 1U);
        BOOST_CHECK(retained_pool.front().state == PoolEntryState::AVAILABLE);
        BOOST_CHECK(!AdoptPaymasterBackup(wallet, true, plan, 2000, preview, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPITAL_RECOVERY_REQUIRES_RESTORED_WALLET");
        // Explicit restore of an already adopted backup quarantines it again.
        BOOST_REQUIRE(MarkPaymasterProviderRestored(database, guarded, error));
        BOOST_CHECK(!CheckPaymasterProviderRestoreGuard(wallet, error));
        BOOST_REQUIRE(AdoptPaymasterBackup(wallet, false, {}, 2000, preview, error));
    }
}

BOOST_AUTO_TEST_CASE(policy_and_enablement_are_atomically_bound)
{
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Provider", 100, identity, error));
    BOOST_CHECK(!SetPaymasterProviderEnabled(m_wallet, true, 101, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_POLICY_NOT_FOUND");

    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_ALL;
    policy.sponsorship_scope = SponsorshipScope::PUBLIC;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 102, error));
    ProviderSettings settings;
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, settings));
    BOOST_CHECK_EQUAL(settings.policy_hash, GetProviderPolicyHash(policy));
    BOOST_CHECK(!settings.enabled);

    BOOST_CHECK(!SetPaymasterProviderEnabled(m_wallet, true, 103, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_SAFETY_POLICY_NOT_FOUND");
    FundingSafetyLimits limits;
    limits.maximum_network_fee_per_transaction = DGBSatoshis{20000000};
    limits.maximum_reserved_network_fee = DGBSatoshis{40000000};
    limits.maximum_network_fee_per_hour = DGBSatoshis{200000000};
    limits.maximum_network_fee_per_day = DGBSatoshis{2000000000};
    limits.maximum_completed_per_hour = 10;
    limits.maximum_completed_per_day = 100;
    ProviderSafetyPolicy safety;
    safety.user_paid = limits;
    safety.public_sponsored = limits;
    safety.maximum_active_quotes_total = 10;
    safety.maximum_active_quotes_per_netgroup = 5;
    safety.maximum_active_quotes_per_recipient = 2;
    safety.maximum_quote_requests_per_netgroup_per_minute = 30;
    BOOST_REQUIRE(SetPaymasterProviderSafetyPolicy(m_wallet, safety, 103, error));

    BOOST_REQUIRE(SetPaymasterProviderEnabled(m_wallet, true, 104, error));
    BOOST_REQUIRE(GetPaymasterProviderSettings(m_wallet, settings));
    BOOST_CHECK(settings.enabled);
    ProviderPolicy persisted;
    BOOST_REQUIRE(GetPaymasterProviderPolicy(m_wallet, persisted));
    BOOST_CHECK_EQUAL(GetProviderPolicyHash(persisted), settings.policy_hash);

    std::vector<ProviderPoolEntry> pool;
    for (uint32_t index = 0; index < 3; ++index) {
        ProviderPoolEntry dgb;
        dgb.outpoint = COutPoint{uint256::ONE, index};
        dgb.purpose = PoolPurpose::ADMISSION;
        dgb.asset = PoolAsset::DGB;
        dgb.script_pub_key = identity.identity_script;
        dgb.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        dgb.confirmation_height = 90;
        dgb.updated_at = 106;
        pool.push_back(dgb);
        ProviderPoolEntry carrier = dgb;
        carrier.outpoint = COutPoint{uint256S("02"), index};
        carrier.asset = PoolAsset::DD_CARRIER;
        carrier.dgb_value = DGBSatoshis{0};
        carrier.carrier_value = DDCents{100};
        pool.push_back(carrier);
    }
    ProviderPoolEntry operational_dgb = pool.front();
    operational_dgb.outpoint = COutPoint{uint256S("03"), 0};
    operational_dgb.purpose = PoolPurpose::OPERATIONAL;
    operational_dgb.dgb_value = policy.maximum_network_fee;
    pool.push_back(operational_dgb);
    ProviderPoolEntry operational_carrier = pool[1];
    operational_carrier.outpoint = COutPoint{uint256S("04"), 0};
    operational_carrier.purpose = PoolPurpose::OPERATIONAL;
    pool.push_back(operational_carrier);
    BOOST_REQUIRE(SetPaymasterProviderPoolEntries(m_wallet, pool, error));
    std::vector<ProviderPoolEntry> persisted_pool;
    BOOST_REQUIRE(GetPaymasterProviderPoolEntries(m_wallet, persisted_pool));
    BOOST_CHECK_EQUAL(persisted_pool.size(), pool.size());
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, pool.front().outpoint));
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, operational_dgb.outpoint));
    std::vector<ProviderPoolEntry> reserved;
    const uint256 reservation_id = uint256S("05");
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveOperationalSlot(m_wallet, reservation_id, true,
                                                  100, 1, 107, reserved, error));
    BOOST_CHECK_EQUAL(reserved.size(), 2U);
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, operational_dgb.outpoint));
    BOOST_CHECK(IsPaymasterInputReserved(m_wallet, operational_carrier.outpoint));
    std::vector<ProviderPoolEntry> retry;
    BOOST_REQUIRE(wallet::test::PaymasterLegacyFixtureAccess::ReserveOperationalSlot(m_wallet, reservation_id, true,
                                                  100, 1, 108, retry, error));
    BOOST_CHECK_EQUAL(retry.size(), 2U);
    BOOST_CHECK(!SetPaymasterProviderPoolEntries(m_wallet, pool, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_ACTIVE_POOL_ENTRY_CONFLICT");
    BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::ReserveOperationalSlot(m_wallet, uint256S("06"), true,
                                                 100, 1, 108, retry, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");

    ProviderPolicy invalid = policy;
    invalid.maximum_network_fee = DGBSatoshis{0};
    BOOST_CHECK(!SetPaymasterProviderPolicy(m_wallet, invalid, 104, error));
    BOOST_REQUIRE(GetPaymasterProviderPolicy(m_wallet, persisted));
    BOOST_CHECK_EQUAL(GetProviderPolicyHash(persisted), settings.policy_hash);
    BOOST_REQUIRE(SetPaymasterProviderEnabled(m_wallet, false, 105, error));
}

BOOST_AUTO_TEST_CASE(carrier_withdrawal_preview_owns_wallet_observation_lock)
{
    for (const bool fail_commit : {false, true}) {
        ScopedPaymasterMockTime clock{2000};
        SyncWithValidationInterfaceQueue();
        CWallet provider_wallet{m_node.chain.get(), "maintenance-approval-test", CreateMockableWalletDatabase()};
        {
            LOCK(provider_wallet.cs_wallet);
            provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            provider_wallet.SetupDescriptorScriptPubKeyMans();
            provider_wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
            provider_wallet.EnsureDDWallet();
        }
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "withdrawal preview", 1000, identity, error));
        ProviderPolicy policy;
        policy.funding_models = FUNDING_MODEL_USER_PAID;
        policy.fee_rate_bps = 50;
        policy.min_payment = DDCents{100};
        policy.max_payment = DDCents{1000000};
        policy.maximum_network_fee = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        BOOST_REQUIRE_MESSAGE(SetPaymasterProviderPolicy(provider_wallet, policy, 1001, error), error);
        ProviderLiquidityPolicy liquidity;
        liquidity.target_admission_dgb = 3;
        liquidity.target_operational_dgb = 1;
        liquidity.target_admission_carriers = 3;
        liquidity.target_operational_carriers = 1;
        liquidity.updated_at = 1002;
        BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 1002, error));
        CMutableTransaction parent;
        parent.SetDigiDollarType(::DD_TX_TRANSFER);
        parent.vin.emplace_back(COutPoint{uint256S("d1"), 0});
        parent.vout.emplace_back(0, identity.identity_script);
        parent.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
            << CScriptNum(::DD_TX_TRANSFER) << CScriptNum(200));
        const auto funding = MakeTransactionRef(parent);
        CMutableTransaction abandoned;
        abandoned.vin.emplace_back(COutPoint{funding->GetHash(), 0});
        abandoned.vout.emplace_back(0, identity.identity_script);
        {
            LOCK(provider_wallet.cs_wallet);
            BOOST_REQUIRE(provider_wallet.AddToWallet(funding, TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
            BOOST_REQUIRE(provider_wallet.AddToWallet(MakeTransactionRef(abandoned), TxStateInactive{true}));
        }
        ProviderPoolEntry carrier;
        carrier.outpoint = COutPoint{funding->GetHash(), 0};
        carrier.asset = PoolAsset::DD_CARRIER;
        carrier.purpose = PoolPurpose::OPERATIONAL;
        carrier.script_pub_key = identity.identity_script;
        carrier.carrier_value = DDCents{200};
        carrier.confirmation_height = 1;
        carrier.updated_at = 1003;
        BOOST_REQUIRE(SetPaymasterProviderPoolEntries(provider_wallet, {carrier}, error));
        WalletContext context;
        context.chain = m_node.chain.get();
        context.args = m_node.args;
        Manager manager{true};
        context.paymaster = &manager;
        paymaster_app::CarrierWithdrawalParameters request;
        request.mode = CarrierWithdrawalMode::RELEASE_SLOT;
        request.source = carrier.outpoint;
        const auto not_releasable = [](const ApplicationError& failure) {
            return failure.code == "PAYMASTER_CARRIER_SLOT_NOT_RELEASABLE";
        };
        // RELEASE_SLOT shares the capital-release predicate: a carrier whose
        // DD value the wallet cannot confirm, or one bound to an input
        // reservation, is not released.
        BOOST_CHECK_EXCEPTION(paymaster_app::WithdrawPaymasterCarrier(context, provider_wallet, request),
                              ApplicationError, not_releasable);
        provider_wallet.GetDDWallet()->AddDDUTXO(carrier.outpoint, 200);
        InputReservation bound;
        bound.outpoint = carrier.outpoint;
        bound.request_id = "550e8400-e29b-41d4-a716-446655449401";
        bound.session_id = GetRandHash();
        BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.WritePaymasterReservation(bound));
        BOOST_CHECK_EXCEPTION(paymaster_app::WithdrawPaymasterCarrier(context, provider_wallet, request),
                              ApplicationError, not_releasable);
        BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.ErasePaymasterReservation(carrier.outpoint));
        // Intentionally no caller-held wallet lock. IsSpent visits the abandoned
        // spend and its GetTxDepthInMainChain lock assertion in this fixture.
        const auto preview = paymaster_app::WithdrawPaymasterCarrier(context, provider_wallet, request);
        BOOST_CHECK(!preview.executed.value_or(true));
        BOOST_CHECK(preview.plan_id.has_value());
        BOOST_CHECK_EQUAL(preview.source_carriers.value_or(0), 1U);
        request.mode = CarrierWithdrawalMode::ALL_EXCESS;
        BOOST_CHECK_EXCEPTION(paymaster_app::WithdrawPaymasterCarrier(context, provider_wallet, request), ApplicationError,
            [](const ApplicationError& failure) {
                return std::string{failure.what()}.rfind("PAYMASTER_CARRIER_WITHDRAWAL_PREVIEW_FAILED", 0) == 0;
            });
        request.mode = CarrierWithdrawalMode::RELEASE_SLOT;
        BOOST_REQUIRE(AcknowledgePaymasterProviderExternalBackup(provider_wallet, 2000, error));
        ProviderBackupStatus backup;
        BOOST_REQUIRE(GetPaymasterProviderBackupStatus(provider_wallet, backup, 2000, error));
        BOOST_CHECK(!ProviderBackupRequired(backup));
        request.execute = true;
        request.plan_id = preview.plan_id;
        auto& database = GetMockableDatabase(provider_wallet);
        const auto before_release = database.m_records;
        if (fail_commit) {
            {
                PaymasterFinalCommitFailure failure{database};
                BOOST_CHECK_THROW(paymaster_app::WithdrawPaymasterCarrier(context, provider_wallet, request), ApplicationError);
                BOOST_REQUIRE(failure.Armed());
            }
            BOOST_REQUIRE(database.m_records.count(PaymasterCheckpointIntentKey()));
            BOOST_CHECK(WithoutPaymasterCheckpointIntent(database.m_records) == before_release);
            BOOST_CHECK(!CheckPaymasterCheckpoint(provider_wallet.GetDatabase(), error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
            continue;
        }
        const auto released = paymaster_app::WithdrawPaymasterCarrier(context, provider_wallet, request);
        BOOST_CHECK(released.executed.value_or(false));
        BOOST_CHECK_EQUAL(released.operational_carrier_target.value_or(99), 0U);
        BOOST_REQUIRE(GetPaymasterProviderBackupStatus(provider_wallet, backup, 2000, error));
        BOOST_CHECK(ProviderBackupRequired(backup));
        BOOST_CHECK_EQUAL(backup.reminder_updated_at, 2001);
        BOOST_REQUIRE(AcknowledgePaymasterProviderExternalBackup(provider_wallet, 2001, error));
        const auto after_backup = database.m_records;
        BOOST_CHECK(paymaster_app::WithdrawPaymasterCarrier(context, provider_wallet, request).executed.value_or(false));
        BOOST_CHECK(database.m_records == after_backup);
        BOOST_REQUIRE(GetPaymasterProviderBackupStatus(provider_wallet, backup, 2001, error));
        BOOST_CHECK(!ProviderBackupRequired(backup));
    }
}


BOOST_AUTO_TEST_CASE(liquidity_approval_binds_provider_policy_atomically)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet provider_wallet{m_node.chain.get(), "maintenance-approval-test", CreateMockableWalletDatabase()};
    {
        LOCK(provider_wallet.cs_wallet);
        provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider_wallet.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "liquidity approval", 1000, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.fee_rate_bps = 0;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{1000000};
    policy.maximum_network_fee = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderPolicy(provider_wallet, policy, 1001, error), error);
    ProviderLiquidityPolicy liquidity;
    liquidity.target_admission_dgb = 3;
    liquidity.target_operational_dgb = 1;
    liquidity.updated_at = 1002;
    BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 1002, error));
    WalletContext context;
    Manager manager{true};
    context.paymaster = &manager;
    const auto before = GetMockableDatabase(provider_wallet).m_records;
    BOOST_CHECK_EXCEPTION(paymaster_app::SaveLiquidityPolicy(context, provider_wallet, liquidity, 1002, uint256S("bad")),
        ApplicationError, [](const ApplicationError& failure) { return failure.code == "PAYMASTER_PROVIDER_POLICY_CHANGED"; });
    BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == before);
    const auto saved = paymaster_app::SaveLiquidityPolicy(context, provider_wallet, liquidity, 1002, GetProviderPolicyHash(policy));
    BOOST_CHECK_EQUAL(saved.updated_at, 2000);
    BOOST_CHECK_EXCEPTION(paymaster_app::SaveLiquidityPolicy(context, provider_wallet, liquidity, 1002, GetProviderPolicyHash(policy)),
        ApplicationError, [](const ApplicationError& failure) { return failure.code == "PAYMASTER_LIQUIDITY_POLICY_CHANGED"; });
}

BOOST_AUTO_TEST_CASE(liquidity_setter_rejects_new_targets_a_user_paid_offer_cannot_use)
{
    CWallet provider_wallet{m_node.chain.get(), "liquidity-target-rule-test", CreateMockableWalletDatabase()};
    {
        LOCK(provider_wallet.cs_wallet);
        provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider_wallet.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "liquidity target rule", 1000, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{1000000};
    policy.maximum_network_fee = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderPolicy(provider_wallet, policy, 1001, error), error);
    ProviderLiquidityPolicy liquidity;
    liquidity.target_admission_dgb = 3;
    liquidity.target_operational_dgb = 1;
    liquidity.target_admission_carriers = 3;
    liquidity.target_operational_carriers = 0;
    liquidity.updated_at = 1002;
    auto& db = GetMockableDatabase(provider_wallet);
    const auto before = db.m_records;
    // A USER_PAID offer can never start with these targets; storing them
    // would only report TARGETS_INCOMPLETE later.
    for (const auto& carriers : {std::pair{3, 0}, std::pair{0, 0}}) {
        liquidity.target_admission_carriers = carriers.first;
        liquidity.target_operational_carriers = carriers.second;
        BOOST_CHECK(!SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 1002, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_USER_PAID_REQUIRES_CARRIER_POOL");
        BOOST_CHECK(db.m_records == before);
    }
    liquidity.target_admission_carriers = 3;
    liquidity.target_operational_carriers = 1;
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 1002, error), error);

    // RELEASE_SLOT stores the released last operational carrier directly.
    liquidity.target_operational_carriers = 0;
    liquidity.updated_at = 1003;
    BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.WritePaymasterLiquidityPolicy(liquidity));
    BOOST_CHECK(!ProviderLiquidityTargetsSatisfyPolicy(liquidity, policy));
    // Editing other settings keeps exactly that released state ...
    liquidity.automatic_replenishment = !liquidity.automatic_replenishment;
    liquidity.updated_at = 1004;
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 1004, error), error);
    // ... but new carrier targets must again be complete for the offer.
    liquidity.target_admission_carriers = 4;
    liquidity.updated_at = 1005;
    BOOST_CHECK(!SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 1005, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_USER_PAID_REQUIRES_CARRIER_POOL");
    liquidity.target_operational_carriers = 1;
    BOOST_REQUIRE_MESSAGE(SetPaymasterProviderLiquidityPolicy(provider_wallet, liquidity, 1005, error), error);
    BOOST_CHECK(ProviderLiquidityTargetsSatisfyPolicy(liquidity, policy));
}

BOOST_AUTO_TEST_CASE(provider_safety_policy_time_never_regresses_below_accounting_high_water)
{
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Provider", 100, identity, error));

    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.sponsorship_scope = SponsorshipScope::PUBLIC;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{1000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 101, error));

    FundingSafetyLimits limits;
    limits.maximum_network_fee_per_transaction = DGBSatoshis{1000};
    limits.maximum_reserved_network_fee = DGBSatoshis{2000};
    limits.maximum_network_fee_per_hour = DGBSatoshis{10000};
    limits.maximum_network_fee_per_day = DGBSatoshis{100000};
    limits.maximum_completed_per_hour = 10;
    limits.maximum_completed_per_day = 100;
    ProviderSafetyPolicy safety;
    safety.user_paid = limits;
    safety.maximum_active_quotes_total = 10;
    safety.maximum_active_quotes_per_netgroup = 5;
    safety.maximum_active_quotes_per_recipient = 2;
    safety.maximum_quote_requests_per_netgroup_per_minute = 30;
    BOOST_REQUIRE(SetPaymasterProviderSafetyPolicy(m_wallet, safety, 102, error));

    ProviderSafetyPolicy persisted;
    ProviderBudgetLedger persisted_ledger;
    BOOST_REQUIRE(GetPaymasterProviderSafetyPolicy(m_wallet, persisted));
    const auto revision = GetProviderSafetyPolicyHash(persisted);
    BOOST_REQUIRE(SetPaymasterProviderSafetyPolicy(m_wallet, safety, 200, error));
    BOOST_REQUIRE(GetPaymasterProviderSafetyPolicy(m_wallet, persisted));
    BOOST_REQUIRE(GetPaymasterProviderBudgetLedger(m_wallet, persisted_ledger));
    BOOST_CHECK(GetProviderSafetyPolicyHash(persisted) == revision);
    BOOST_CHECK_EQUAL(persisted.updated_at, 102);
    BOOST_CHECK_EQUAL(persisted_ledger.accounting_time_high_water, 200);

    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        ProviderBudgetLedger ledger;
        BOOST_REQUIRE(batch.ReadPaymasterProviderBudgetLedger(ledger));
        ledger.accounting_time_high_water = 500;
        BOOST_REQUIRE(batch.WritePaymasterProviderBudgetLedger(ledger));
    }

    // An actual revision still uses the accounting clock after a rollback.
    --safety.maximum_active_quotes_total;
    BOOST_REQUIRE(SetPaymasterProviderSafetyPolicy(m_wallet, safety, 250, error));
    BOOST_REQUIRE(GetPaymasterProviderSafetyPolicy(m_wallet, persisted));
    BOOST_REQUIRE(GetPaymasterProviderBudgetLedger(m_wallet, persisted_ledger));
    BOOST_CHECK(GetProviderSafetyPolicyHash(persisted) != revision);
    BOOST_CHECK_EQUAL(persisted.maximum_active_quotes_total, 9);
    BOOST_CHECK_EQUAL(persisted.updated_at, 500);
    BOOST_CHECK_EQUAL(persisted_ledger.accounting_time_high_water, 500);
}

namespace {
void CheckCapacityProofReservationLifecycle(WalletTestingSetup& fixture, uint16_t version,
                                           bool fail_commit = false)
{
    auto& m_wallet = fixture.m_wallet;
    auto& m_node = fixture.m_node;
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Capacity Provider", 100, identity, error));

    CMutableTransaction creating;
    creating.vin.emplace_back(COutPoint{uint256::ONE, 9});
    creating.vout.emplace_back(20000000, identity.identity_script);
    creating.vout.emplace_back(0, identity.identity_script);
    for (int slot = 0; slot < 3; ++slot) {
        creating.vout.emplace_back(20000000, identity.identity_script);
        creating.vout.emplace_back(0, identity.identity_script);
    }
    const CTransactionRef creating_tx{MakeTransactionRef(std::move(creating))};
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(m_wallet.AddToWallet(creating_tx, TxStateInMempool{}));
    }

    ProviderPoolEntry dgb;
    dgb.outpoint = COutPoint{creating_tx->GetHash(), 0};
    dgb.purpose = PoolPurpose::OPERATIONAL;
    dgb.asset = PoolAsset::DGB;
    dgb.state = PoolEntryState::AVAILABLE;
    dgb.script_pub_key = identity.identity_script;
    dgb.dgb_value = DGBSatoshis{20000000};
    dgb.confirmation_height = 90;
    dgb.updated_at = 101;
    ProviderPoolEntry carrier;
    carrier.outpoint = COutPoint{creating_tx->GetHash(), 1};
    carrier.purpose = PoolPurpose::OPERATIONAL;
    carrier.asset = PoolAsset::DD_CARRIER;
    carrier.state = PoolEntryState::AVAILABLE;
    carrier.script_pub_key = identity.identity_script;
    carrier.carrier_value = DDCents{100};
    carrier.confirmation_height = 90;
    carrier.updated_at = 101;

    constexpr int64_t now{110};
    const uint256 genesis{Params().GenesisBlock().GetHash()};
    const uint256 reference_block{uint256S("a2")};
    PaymasterCapacityRequest request;
    request.version = version;
    request.genesis_hash = genesis;
    request.provider_id = identity.provider_id;
    request.request_id = "550e8400-e29b-41d4-a716-4466554400a3";
    request.session_id = uint256S("a6");
    request.client_nonce = uint256S("a3");
    request.funding_model = FundingModel::USER_PAID;
    request.requires_carrier = true;
    request.created_at = 100;
    request.expires_at = 160;

    PaymasterCapacityProof proof;
    BOOST_REQUIRE_MESSAGE(BuildPaymasterCapacityProof(
                              m_wallet, identity, request, {carrier, dgb}, genesis,
                              reference_block, now, proof, error),
                          error);
    BOOST_CHECK_EQUAL(proof.provider_id, identity.provider_id);
    BOOST_CHECK_EQUAL(proof.version, version);
    BOOST_CHECK_EQUAL(proof.request_id, request.request_id);
    BOOST_CHECK_EQUAL(proof.session_id, request.session_id);
    BOOST_CHECK_EQUAL(proof.client_nonce, request.client_nonce);
    BOOST_CHECK(proof.funding_model == request.funding_model);
    BOOST_CHECK_EQUAL(proof.requires_carrier, request.requires_carrier);
    BOOST_CHECK(!proof.snapshot_id.IsNull());
    BOOST_CHECK_EQUAL(proof.created_at, request.created_at);
    BOOST_CHECK_EQUAL(proof.expires_at, request.expires_at);
    BOOST_REQUIRE_EQUAL(proof.liquidity_slots.size(), 1U);
    BOOST_REQUIRE_EQUAL(proof.liquidity_slots.front().dgb_inputs.size(), 1U);
    BOOST_REQUIRE(proof.liquidity_slots.front().carrier.has_value());
    BOOST_CHECK(proof.liquidity_slots.front().dgb_inputs.front().input.outpoint == dgb.outpoint);
    BOOST_CHECK(proof.liquidity_slots.front().carrier->carrier.outpoint == carrier.outpoint);

    CTxDestination destination;
    BOOST_REQUIRE(ExtractDestination(identity.identity_script, destination));
    const auto* taproot{std::get_if<WitnessV1Taproot>(&destination)};
    BOOST_REQUIRE(taproot != nullptr);
    const XOnlyPubKey output_key{*taproot};
    CapacityChainstateCallbacks chainstate;
    chainstate.validate_reference_block = [&](const uint256& block, std::string&) {
        return block == reference_block;
    };
    chainstate.validate_dgb_input = [&](const VerifiedDGBInput& input,
                                        XOnlyPubKey& actual_key, std::string&) {
        actual_key = output_key;
        return input.outpoint == dgb.outpoint && input.value == dgb.dgb_value;
    };
    chainstate.validate_dd_carrier = [&](const VerifiedDDCarrier& input,
                                         XOnlyPubKey& actual_key, std::string&) {
        actual_key = output_key;
        return input.outpoint == carrier.outpoint && input.value == carrier.carrier_value;
    };
    BOOST_CHECK(ValidateCapacityProof(proof, request, genesis, identity.identity_key,
                                      chainstate, now, error));

    ProviderPoolEntry unavailable{dgb};
    unavailable.state = PoolEntryState::RESERVED;
    unavailable.reservation_id = uint256S("a4");
    BOOST_CHECK(!BuildPaymasterCapacityProof(
        m_wallet, identity, request, {unavailable}, genesis,
        reference_block, now, proof, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_SLOT_NOT_AVAILABLE");

    ProviderPoolEntry wrong_value{dgb};
    ++wrong_value.dgb_value.value;
    BOOST_CHECK(!BuildPaymasterCapacityProof(
        m_wallet, identity, request, {wrong_value, carrier}, genesis,
        reference_block, now, proof, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_DGB_PREVOUT_MISMATCH");

    ProviderPolicy policy;
    // This request needs a carrier; sponsored-only fallback is a separate model.
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.sponsorship_scope = SponsorshipScope::PUBLIC;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{100000};
    policy.maximum_network_fee = DGBSatoshis{10000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(m_wallet, policy, 111, error));
    FundingSafetyLimits limits;
    limits.maximum_network_fee_per_transaction = DGBSatoshis{10000000};
    limits.maximum_reserved_network_fee = DGBSatoshis{20000000};
    limits.maximum_network_fee_per_hour = DGBSatoshis{100000000};
    limits.maximum_network_fee_per_day = DGBSatoshis{1000000000};
    limits.maximum_completed_per_hour = 10;
    limits.maximum_completed_per_day = 100;
    ProviderSafetyPolicy safety;
    safety.user_paid = limits;
    safety.public_sponsored = limits;
    safety.maximum_active_quotes_total = 10;
    safety.maximum_active_quotes_per_netgroup = 5;
    safety.maximum_active_quotes_per_recipient = 2;
    safety.maximum_quote_requests_per_netgroup_per_minute = 30;
    BOOST_REQUIRE(SetPaymasterProviderSafetyPolicy(
        m_wallet, safety, 111, error));
    BOOST_REQUIRE(SetPaymasterProviderPoolEntries(m_wallet, {carrier, dgb}, error));

    // Full readiness also requires admission inventory. Keep the operational
    // reservation/expiry fixture below limited to its exact two resources.
    std::vector<ProviderPoolEntry> readiness_pool{carrier, dgb};
    for (uint32_t slot = 0; slot < 3; ++slot) {
        auto admission_dgb = dgb;
        admission_dgb.purpose = PoolPurpose::ADMISSION;
        admission_dgb.outpoint.n = 2 + 2 * slot;
        auto admission_carrier = carrier;
        admission_carrier.purpose = PoolPurpose::ADMISSION;
        admission_carrier.outpoint.n = 3 + 2 * slot;
        readiness_pool.push_back(admission_dgb);
        readiness_pool.push_back(admission_carrier);
    }

    const std::vector<unsigned char> canonical_netgroup{
        5, 0x13, 0x37, 0x42, 0x56, 0x68, 0x79, 0x8a, 0x9b, 0xac, 0xbd};
    PaymasterStore store{m_wallet};

    PaymasterCapacityRequest reserved_request{request};
    reserved_request.client_nonce = uint256S("a5");
    reserved_request.created_at = 112;
    reserved_request.expires_at = 172;
    PaymasterCapacityProof reserved_proof;
    std::vector<ProviderPoolEntry> reserved;
    {
        // A readable old pool can still say AVAILABLE after an abandoned
        // withdrawal. The signed maintenance journal independently vetoes
        // both ordinary slot reservation and a newly signed capacity proof.
        const auto replacement = m_wallet.GetNewDestination(OutputType::BECH32M, "retained maintenance");
        BOOST_REQUIRE(replacement);
        ProviderMaintenanceRecord maintenance;
        maintenance.kind = ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS;
        maintenance.operation_id = uint256S("a51");
        maintenance.plan_id = uint256S("a52");
        maintenance.state = ProviderMaintenanceState::FAILED;
        maintenance.transaction_id = uint256S("a53");
        maintenance.source_inputs = {carrier.outpoint};
        maintenance.withdrawal_excess_script_pub_key = identity.identity_script;
        maintenance.withdrawal_excess_amount = DDCents{100};
        maintenance.maximum_fee = DGBSatoshis{2000};
        maintenance.actual_fee = DGBSatoshis{1000};
        maintenance.created_at = maintenance.updated_at = 111;
        ProviderMaintenanceOutput output;
        output.asset = PoolAsset::DD_CARRIER;
        output.purpose = PoolPurpose::OPERATIONAL;
        output.script_pub_key = GetScriptForDestination(*replacement);
        output.carrier_value = DDCents{100};
        maintenance.outputs = {output};
        ProviderMaintenanceLedger ledger;
        ledger.records = {maintenance};
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE_MESSAGE(batch.WritePaymasterMaintenanceLedger(ledger), error);
        const auto before = GetMockableDatabase(m_wallet).m_records;
        BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::ReserveOperationalSlot(m_wallet, reserved_request.client_nonce,
            true, 100, 1, 112, reserved, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
        BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(m_wallet, identity, reserved_request,
            genesis, reference_block, 100, 1, canonical_netgroup, 112, reserved_proof, reserved, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
        BOOST_CHECK(reserved.empty());
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
        BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ProviderMaintenanceLedger{}));
    }
    for (const COutPoint& outpoint : {dgb.outpoint, carrier.outpoint}) {
        {
            LOCK(m_wallet.cs_wallet);
            BOOST_REQUIRE(m_wallet.LockCoin(outpoint));
        }
        const auto before = GetMockableDatabase(m_wallet).m_records;
        BOOST_CHECK_EQUAL(GetPaymasterProviderPoolReadiness(m_wallet, readiness_pool, policy, 100, 1).complete_operational_slots, 0U);
        BOOST_CHECK(!wallet::test::PaymasterLegacyFixtureAccess::ReserveOperationalSlot(m_wallet, reserved_request.client_nonce,
            true, 100, 1, 112, reserved, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
        BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(m_wallet, identity, reserved_request,
            genesis, reference_block, 100, 1, canonical_netgroup, 112, reserved_proof, reserved, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
        BOOST_CHECK(reserved.empty());
        BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
        {
            LOCK(m_wallet.cs_wallet);
            BOOST_REQUIRE(m_wallet.UnlockCoin(outpoint));
        }
    }
    BOOST_CHECK_EQUAL(GetPaymasterProviderPoolReadiness(m_wallet, readiness_pool, policy, 100, 1).complete_operational_slots, 1U);
    BOOST_REQUIRE_MESSAGE(ReserveAndBuildPaymasterCapacityProof(
                              m_wallet, identity, reserved_request, genesis,
                              reference_block, 100, 1, canonical_netgroup, 112,
                              reserved_proof,
                              reserved, error),
                          error);
    BOOST_REQUIRE_EQUAL(reserved.size(), 2U);
    BOOST_CHECK(std::all_of(reserved.begin(), reserved.end(), [&](const auto& entry) {
        return entry.state == PoolEntryState::RESERVED &&
               entry.reservation_id == reserved_request.client_nonce;
    }));
    {
        auto restarted_database =
            DuplicateMockDatabase(m_wallet.GetDatabase());
        CWallet restarted_wallet{m_node.chain.get(),
                                 "capacity-drain-restart",
                                 std::move(restarted_database)};
        BOOST_REQUIRE(restarted_wallet.LoadWallet() == DBErrors::LOAD_OK);
        PaymasterStore restarted_store{restarted_wallet};
        ScopedPaymasterMockTime mock_time{113};
        bool has_drain_work{false};
        BOOST_REQUIRE_MESSAGE(restarted_store.HasProviderDrainWork(
                                  identity.provider_id, has_drain_work, error),
                              error);
        BOOST_CHECK(has_drain_work);
    }
    ProviderBudgetLedger admission_ledger;
    {
        LOCK(m_wallet.cs_wallet);
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}
                          .ReadPaymasterProviderBudgetLedger(admission_ledger));
    }
    BOOST_REQUIRE_EQUAL(admission_ledger.capacity_admissions.size(), 1U);
    BOOST_CHECK_EQUAL(admission_ledger.capacity_admissions.front().netgroup_bucket,
                      GetNetgroupBudgetBucket(admission_ledger,
                                              canonical_netgroup));

    {
        // A persisted proof is only a replay barrier when the budget admission
        // from its atomic reservation is absent. It must neither authorize a
        // quote continuation nor prevent an automatic provider from starting
        // solely to replenish unrelated missing liquidity.
        auto orphan_database =
            DuplicateMockDatabase(m_wallet.GetDatabase());
        WalletBatch orphan_batch{*orphan_database};
        ProviderBudgetLedger orphan_ledger;
        BOOST_REQUIRE(orphan_batch.ReadPaymasterProviderBudgetLedger(
            orphan_ledger));
        orphan_ledger.capacity_admissions.clear();
        // Inject an incomplete snapshot, not a legitimate mutation by a
        // second provider copy that would advance the original checkpoint.
        BOOST_REQUIRE(orphan_database->MakeBatch()->Write(
            DBKeys::PAYMASTER_PROVIDER_BUDGET, orphan_ledger));

        CWallet orphan_wallet{m_node.chain.get(),
                              "orphan-capacity-drain-restart",
                              std::move(orphan_database)};
        BOOST_REQUIRE(orphan_wallet.LoadWallet() == DBErrors::LOAD_OK);
        PaymasterStore orphan_store{orphan_wallet};
        ScopedPaymasterMockTime mock_time{113};
        bool has_drain_work{true};
        BOOST_REQUIRE_MESSAGE(orphan_store.HasProviderDrainWork(
                                  identity.provider_id, has_drain_work, error),
                              error);
        BOOST_CHECK(!has_drain_work);
    }
    BOOST_REQUIRE_MESSAGE(CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error), error);

    CDataStream admission_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    admission_stream << admission_ledger;
    const auto admission_bytes = MakeUCharSpan(admission_stream);
    BOOST_CHECK(std::search(admission_bytes.begin(), admission_bytes.end(),
                            canonical_netgroup.begin(), canonical_netgroup.end()) ==
                admission_bytes.end());

    PaymasterCapacityProof retry_proof;
    std::vector<ProviderPoolEntry> retry_reserved;
    BOOST_REQUIRE_MESSAGE(ReserveAndBuildPaymasterCapacityProof(
                              m_wallet, identity, reserved_request, genesis,
                              reference_block, 100, 1, canonical_netgroup, 113,
                              retry_proof,
                              retry_reserved, error),
                          error);
    BOOST_CHECK_EQUAL(retry_proof.snapshot_id, reserved_proof.snapshot_id);
    BOOST_CHECK(retry_proof.identity_signature == reserved_proof.identity_signature);
    BOOST_CHECK(retry_proof.liquidity_slots.front().dgb_inputs.front().control_proof.signature ==
                reserved_proof.liquidity_slots.front().dgb_inputs.front().control_proof.signature);
    BOOST_CHECK(retry_proof.liquidity_slots.front().carrier->control_proof.signature ==
                reserved_proof.liquidity_slots.front().carrier->control_proof.signature);
    CDataStream first_serialized{SER_NETWORK, ::PROTOCOL_VERSION};
    CDataStream retry_serialized{SER_NETWORK, ::PROTOCOL_VERSION};
    first_serialized << reserved_proof;
    retry_serialized << retry_proof;
    const auto first_bytes = MakeUCharSpan(first_serialized);
    const auto retry_bytes = MakeUCharSpan(retry_serialized);
    BOOST_CHECK(std::vector<unsigned char>(first_bytes.begin(), first_bytes.end()) ==
                std::vector<unsigned char>(retry_bytes.begin(), retry_bytes.end()));
    BOOST_REQUIRE_EQUAL(retry_reserved.size(), reserved.size());
    BOOST_CHECK_EQUAL(retry_reserved.front().reservation_id,
                      reserved_request.client_nonce);

    PaymasterCapacityRequest session_conflict{reserved_request};
    session_conflict.client_nonce = uint256S("aa");
    BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(
        m_wallet, identity, session_conflict, genesis, reference_block,
        100, 1, canonical_netgroup, 113, retry_proof, retry_reserved, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_SESSION_CONFLICT");

    PaymasterCapacityRequest competing_request{reserved_request};
    competing_request.request_id = "550e8400-e29b-41d4-a716-4466554400a4";
    competing_request.session_id = uint256S("a8");
    competing_request.client_nonce = uint256S("a9");
    BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(
        m_wallet, identity, competing_request, genesis, reference_block,
        100, 1, canonical_netgroup, 113, retry_proof, retry_reserved, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");

    PaymasterCapacityRequest conflicting_request{reserved_request};
    conflicting_request.session_id = uint256S("a7");
    BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(
        m_wallet, identity, conflicting_request, genesis, reference_block,
        100, 1, canonical_netgroup, 113, retry_proof, retry_reserved, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_REQUEST_CONFLICT");

    auto& database = GetMockableDatabase(m_wallet);
    const MockableData before_expiry = database.m_records;
    size_t expired_reservations{0};
    {
        ScopedPaymasterMockTime mock_time{173};
        bool has_drain_work{true};
        BOOST_REQUIRE_MESSAGE(store.HasProviderDrainWork(
                                  identity.provider_id, has_drain_work, error),
                              error);
        BOOST_CHECK(!has_drain_work);
    }
    for (size_t failing_write = 0; failing_write < 4; ++failing_write) {
        database.FailWriteAt(failing_write);
        BOOST_CHECK(!store.ExpireProviderCapacityReservations(
            173, expired_reservations, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        BOOST_CHECK_EQUAL(expired_reservations, 0U);
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before_expiry);
    }
    if (fail_commit) {
        {
            PaymasterFinalCommitFailure failure{database};
            BOOST_CHECK(!store.ExpireProviderCapacityReservations(
                173, expired_reservations, error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_COMMIT");
            BOOST_CHECK_EQUAL(expired_reservations, 0U);
            BOOST_REQUIRE(failure.Armed());
        }
        BOOST_REQUIRE(database.m_records.count(PaymasterCheckpointIntentKey()));
        BOOST_CHECK(WithoutPaymasterCheckpointIntent(database.m_records) == before_expiry);
        // The independent checkpoint is advanced before DB commit. A failed
        // commit must keep the old reservation and require recovery review.
        BOOST_CHECK(!CheckPaymasterCheckpoint(m_wallet.GetDatabase(), error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED");
        BOOST_CHECK(!store.ExpireProviderCapacityReservations(
            173, expired_reservations, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_DATABASE_WRITE");
        BOOST_CHECK_EQUAL(expired_reservations, 0U);
        BOOST_CHECK(WithoutPaymasterCheckpointIntent(database.m_records) == before_expiry);
        wallet::CWallet recovered{m_node.chain.get(), "capacity-exact-intent-restart", DuplicateMockDatabase(database)};
        BOOST_REQUIRE(recovered.LoadWallet() == DBErrors::LOAD_OK);
        BOOST_REQUIRE(CheckPaymasterCheckpoint(recovered.GetDatabase(), error));
        std::vector<ProviderPoolEntry> recovered_pool;
        ProviderBudgetLedger recovered_budget;
        WalletBatch replayed{recovered.GetDatabase()};
        BOOST_REQUIRE(replayed.ReadPaymasterProviderPool(recovered_pool));
        BOOST_CHECK(std::none_of(recovered_pool.begin(), recovered_pool.end(), [&](const auto& entry) {
            return entry.reservation_id == reserved_request.client_nonce;
        }));
        BOOST_REQUIRE(replayed.ReadPaymasterProviderBudgetLedger(recovered_budget));
        BOOST_CHECK(std::none_of(recovered_budget.capacity_admissions.begin(), recovered_budget.capacity_admissions.end(),
            [&](const auto& admission) { return admission.state == CapacityAdmissionState::RESERVED; }));
        return;
    }

    BOOST_REQUIRE_MESSAGE(store.ExpireProviderCapacityReservations(
                              173, expired_reservations, error),
                          error);
    BOOST_CHECK_EQUAL(expired_reservations, 1U);
    std::vector<ProviderPoolEntry> released_pool;
    ProviderCapacityReleaseRecord release;
    CDataStream reserved_request_stream{SER_NETWORK, ::PROTOCOL_VERSION};
    reserved_request_stream << reserved_request;
    const uint256 reserved_request_hash{Hash(MakeUCharSpan(reserved_request_stream))};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(released_pool));
        BOOST_REQUIRE(batch.ReadPaymasterCapacityRelease(reserved_request_hash,
                                                         release));
    }
    BOOST_REQUIRE_EQUAL(released_pool.size(), 2U);
    BOOST_CHECK(std::all_of(released_pool.begin(), released_pool.end(),
                            [](const auto& entry) {
                                return entry.state == PoolEntryState::AVAILABLE &&
                                       entry.reservation_id.IsNull() &&
                                       entry.updated_at == 173;
                            }));
    BOOST_CHECK_EQUAL(release.client_nonce, reserved_request.client_nonce);
    BOOST_CHECK_EQUAL(release.released_at, 173);
    {
        // A release remains terminal even if the wall clock subsequently
        // appears to move back inside the old proof window.
        ScopedPaymasterMockTime mock_time{171};
        bool has_drain_work{true};
        BOOST_REQUIRE_MESSAGE(store.HasProviderDrainWork(
                                  identity.provider_id, has_drain_work, error),
                              error);
        BOOST_CHECK(!has_drain_work);
    }
    auto expiry_restart = DuplicateMockDatabase(m_wallet.GetDatabase());
    WalletBatch expiry_restart_batch{*expiry_restart};
    std::vector<ProviderPoolEntry> restarted_released_pool;
    ProviderCapacityReleaseRecord restarted_release;
    BOOST_REQUIRE(expiry_restart_batch.ReadPaymasterProviderPool(
        restarted_released_pool));
    BOOST_REQUIRE(expiry_restart_batch.ReadPaymasterCapacityRelease(
        reserved_request_hash, restarted_release));
    BOOST_REQUIRE_EQUAL(restarted_released_pool.size(), released_pool.size());
    for (size_t index = 0; index < released_pool.size(); ++index) {
        BOOST_CHECK(restarted_released_pool[index].outpoint ==
                    released_pool[index].outpoint);
        BOOST_CHECK(restarted_released_pool[index].state ==
                    released_pool[index].state);
        BOOST_CHECK_EQUAL(restarted_released_pool[index].reservation_id,
                          released_pool[index].reservation_id);
        BOOST_CHECK_EQUAL(restarted_released_pool[index].updated_at,
                          released_pool[index].updated_at);
    }
    BOOST_CHECK_EQUAL(restarted_release.request_hash, reserved_request_hash);
    BOOST_CHECK_EQUAL(restarted_release.client_nonce,
                      reserved_request.client_nonce);
    BOOST_REQUIRE(store.ExpireProviderCapacityReservations(
        174, expired_reservations, error));
    BOOST_CHECK_EQUAL(expired_reservations, 0U);

    // The durable response and indexes remain replay barriers. Even with a
    // simulated wall-clock rollback into the old proof window, releasing its
    // pool reservation cannot reactivate it.
    BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(
        m_wallet, identity, reserved_request, genesis, reference_block,
        100, 1, canonical_netgroup, 171, retry_proof, retry_reserved, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_RESPONSE_DGB_MISMATCH");

    PaymasterCapacityRequest rebound_request{reserved_request};
    rebound_request.request_id = "550e8400-e29b-41d4-a716-4466554400b3";
    rebound_request.session_id = uint256S("b6");
    rebound_request.client_nonce = uint256S("b5");
    rebound_request.created_at = 174;
    rebound_request.expires_at = 234;
    PaymasterCapacityProof rebound_proof;
    std::vector<ProviderPoolEntry> rebound_reserved;
    {
        // The provider's clock can reach expiry while a client's request
        // still starts inside the previous signed window. No new proof may
        // backdate the same resources into that window, even after release.
        auto delayed_request = rebound_request;
        delayed_request.created_at = 171;
        delayed_request.expires_at = 231;
        const auto before = database.m_records;
        BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(m_wallet, identity, delayed_request,
            genesis, reference_block, 100, 1, canonical_netgroup, 174,
            rebound_proof, rebound_reserved, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
        BOOST_CHECK(rebound_proof.identity_signature.empty());
        BOOST_CHECK(rebound_reserved.empty());
        BOOST_CHECK(database.m_records == before);
    }
    BOOST_REQUIRE_MESSAGE(ReserveAndBuildPaymasterCapacityProof(
                              m_wallet, identity, rebound_request, genesis,
                              reference_block, 100, 1, canonical_netgroup, 174,
                              rebound_proof,
                              rebound_reserved, error),
                          error);
    BOOST_REQUIRE_EQUAL(rebound_reserved.size(), 2U);
    {
        ScopedPaymasterMockTime mock_time{175};
        bool has_drain_work{false};
        BOOST_REQUIRE_MESSAGE(store.HasProviderDrainWork(
                                  identity.provider_id, has_drain_work, error),
                              error);
        BOOST_CHECK(has_drain_work);
    }

    // Reusing the same physical slot for a new nonce must not make an older
    // persisted response valid again.
    BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(
        m_wallet, identity, reserved_request, genesis, reference_block,
        100, 1, canonical_netgroup, 171, retry_proof, retry_reserved, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CAPACITY_RESPONSE_DGB_MISMATCH");

    // Model the crash boundary at which an accepted user PSBT already proves
    // that an authorization flow bound this nonce while the pool still
    // carries the original capacity reservation. Cleanup must retain every
    // slot without manufacturing provider-signature authority.
    PaymentSession bound_session;
    bound_session.request_id = rebound_request.request_id;
    bound_session.session_id = rebound_request.session_id;
    bound_session.canonical_request_hash = uint256S("b7");
    bound_session.state = SessionState::PENDING_PROVIDER;
    bound_session.pending_phase = PendingPhase::USER_SIGNATURE_SENT;
    bound_session.created_at = 175;
    bound_session.updated_at = 175;
    bound_session.provider_side = true;
    ProviderAttempt bound_attempt;
    bound_attempt.session_id = bound_session.session_id;
    bound_attempt.attempt_id = uint256S("b8");
    bound_attempt.provider_id = identity.provider_id;
    bound_attempt.provider_identity_key = identity.identity_key;
    bound_attempt.state = AttemptState::USER_PSBT_ACCEPTED;
    bound_attempt.client_nonce = rebound_request.client_nonce;
    bound_attempt.created_at = 175;
    bound_attempt.updated_at = 175;
    bound_session.attempt_ids = {bound_attempt.attempt_id};
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.TxnBegin());
        BOOST_REQUIRE(batch.WritePaymasterSession(bound_session));
        BOOST_REQUIRE(batch.WritePaymasterSessionId(bound_session.session_id,
                                                    bound_session.request_id));
        BOOST_REQUIRE(batch.WritePaymasterAttempt(bound_attempt));
        BOOST_REQUIRE(batch.TxnCommit());
    }
    BOOST_REQUIRE(store.ExpireProviderCapacityReservations(
        235, expired_reservations, error));
    BOOST_CHECK_EQUAL(expired_reservations, 0U);
    std::vector<ProviderPoolEntry> bound_pool;
    {
        LOCK(m_wallet.cs_wallet);
        WalletBatch batch{m_wallet.GetDatabase()};
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(bound_pool));
        CDataStream request_stream{SER_NETWORK, ::PROTOCOL_VERSION};
        request_stream << rebound_request;
        BOOST_CHECK(!batch.HasPaymasterCapacityRelease(
            Hash(MakeUCharSpan(request_stream))));
    }
    BOOST_REQUIRE_EQUAL(bound_pool.size(), 2U);
    BOOST_CHECK(std::all_of(bound_pool.begin(), bound_pool.end(),
                            [&](const auto& entry) {
                                return entry.state == PoolEntryState::RESERVED &&
                                       entry.reservation_id ==
                                           rebound_request.client_nonce;
                            }));
}

} // namespace

BOOST_AUTO_TEST_CASE(capacity_proof_is_signed_from_exact_available_operational_slot)
{
    CheckCapacityProofReservationLifecycle(*this, DigiDollar::Paymaster::PROTOCOL_VERSION);
}

BOOST_AUTO_TEST_CASE(v5_capacity_proof_survives_reload_replay_and_atomic_release)
{
    CheckCapacityProofReservationLifecycle(*this, LEGACY_DIRECT_PROTOCOL_VERSION);
}

BOOST_AUTO_TEST_CASE(provider_first_capacity_survives_reload_drain_replay_and_release)
{
    CheckCapacityProofReservationLifecycle(*this, PROVIDER_FIRST_DIRECT_PROTOCOL_VERSION);
}

BOOST_AUTO_TEST_CASE(capacity_expiry_failed_commit_preserves_checkpoint_guard)
{
    CheckCapacityProofReservationLifecycle(*this, DigiDollar::Paymaster::PROTOCOL_VERSION, true);
}

BOOST_AUTO_TEST_CASE(v5_capacity_expiry_failed_commit_preserves_checkpoint_guard)
{
    CheckCapacityProofReservationLifecycle(*this, LEGACY_DIRECT_PROTOCOL_VERSION, true);
}

BOOST_AUTO_TEST_CASE(pool_setup_journal_survives_abort_and_rejects_unknown_records)
{
    LOCK(m_wallet.cs_wallet);
    CKey key;
    key.MakeNewKey(true);
    ProviderMaintenanceOutput output;
    output.asset = PoolAsset::DGB;
    output.purpose = PoolPurpose::ADMISSION;
    output.script_pub_key = GetScriptForDestination(WitnessV1Taproot{XOnlyPubKey{key.GetPubKey()}});
    output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
    ProviderMaintenanceRecord record;
    record.kind = ProviderMaintenanceKind::PREPARE_DGB;
    record.operation_id = uint256S("a1");
    record.plan_id = uint256S("a2");
    record.preparation_authorization = uint256S("a3");
    record.preparation_request = uint256S("a4");
    record.maximum_fee = DGBSatoshis{20000000};
    record.created_at = record.updated_at = 1000;
    record.outputs = {output};
    ProviderMaintenanceLedger ledger;
    ledger.records = {record};
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    ProviderMaintenanceLedger loaded;
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(loaded));
    BOOST_REQUIRE_EQUAL(loaded.records.size(), 1U);
    BOOST_CHECK(loaded.records.front().preparation_request == record.preparation_request);
    const auto original = GetMockableDatabase(m_wallet).m_records;

    ledger.records.front().preparation_error = "PAYMASTER_POOL_WAITING_DGB";
    BOOST_REQUIRE(batch.TxnBegin());
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE(batch.TxnAbort());
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == original);
    GetMockableDatabase(m_wallet).FailWriteAt(0);
    BOOST_CHECK(!batch.WritePaymasterMaintenanceLedger(ledger));
    GetMockableDatabase(m_wallet).ClearFailureInjection();
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == original);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(loaded));
    BOOST_CHECK(loaded.records.front().preparation_error.empty());

    // Bypass the writer only to emulate an unsupported/corrupt disk record.
    ledger.records.front().version = ProviderMaintenanceRecord::CURRENT_VERSION + 1;
    auto raw = m_wallet.GetDatabase().MakeBatch();
    BOOST_REQUIRE(raw->Write(DBKeys::PAYMASTER_MAINTENANCE_LEDGER, ledger));
    BOOST_CHECK(batch.ReadPaymasterMaintenanceLedgerWithStatus(loaded) == DatabaseReadStatus::READ_ERROR);
}


BOOST_AUTO_TEST_CASE(carrier_funding_waits_require_an_explicit_planner_shortfall)
{
    using paymaster_app::CarrierFundingShortage;
    BOOST_CHECK_EQUAL(CarrierFundingShortage(DDTransferPlanError::INSUFFICIENT_DD_INPUTS).value(), "PAYMASTER_POOL_WAITING_FUNDS");
    BOOST_CHECK_EQUAL(CarrierFundingShortage(DDTransferPlanError::INSUFFICIENT_DGB_FEE_INPUTS).value(), "PAYMASTER_POOL_WAITING_DGB");
    for (const auto code : {DDTransferPlanError::NONE, DDTransferPlanError::INVALID_REQUEST,
                            DDTransferPlanError::INVALID_DD_INPUTS, DDTransferPlanError::CAPACITY,
                            DDTransferPlanError::DD_AVAILABILITY_UNKNOWN}) {
        BOOST_CHECK(!CarrierFundingShortage(code));
    }
}

BOOST_AUTO_TEST_CASE(empty_wallet_refill_waits_for_funds_without_duplicate_plans)
{
    ScopedRefillTxIndex txindex{m_node};
    m_wallet.SetBroadcastTransactions(true);
    using namespace paymaster_rpc::internal;
    ScopedPaymasterMockTime clock{2000};
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    ProviderPolicy offer;
    offer.funding_models = FUNDING_MODEL_SPONSORED;
    offer.min_payment = DDCents{100};
    offer.max_payment = DDCents{100000};
    offer.maximum_network_fee = DGBSatoshis{20000000};
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterPolicy(offer));
    ProviderLiquidityPolicy policy;
    policy.paid_maintenance_approved = true;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{10000000};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{20000000};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{30000000};
    policy.updated_at = 1000;
    // Automatic refill plans only against the enrolled policy and journal.
    ProviderSettings settings;
    settings.enabled = true;
    settings.operation_mode = ProviderOperationMode::AUTOMATIC;
    settings.policy_hash = GetProviderPolicyHash(offer);
    settings.updated_at = policy.updated_at;
    BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
    BOOST_REQUIRE(batch.WritePaymasterLiquidityPolicy(policy));
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ProviderMaintenanceLedger{}));
    std::string error;
    uint256 operation_id;
    for (int attempt = 0; attempt < 2; ++attempt) {
        BOOST_CHECK(!RunAutomaticDGBReplenishment(m_wallet, policy, 0, 1, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_POOL_WAITING_DGB");
        BOOST_CHECK(m_wallet.mapWallet.empty());
        ProviderMaintenanceLedger ledger;
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
        BOOST_REQUIRE_EQUAL(ledger.records.size(), 1U);
        const auto& record = ledger.records.front();
        BOOST_CHECK(record.state == ProviderMaintenanceState::PLANNED);
        BOOST_CHECK(record.transaction_id.IsNull());
        BOOST_CHECK_EQUAL(record.actual_fee.value, 0);
        if (attempt == 0) operation_id = record.operation_id;
        else BOOST_CHECK(record.operation_id == operation_id);
    }
    m_wallet.EnsureDDWallet();
    policy.target_admission_carriers = REQUIRED_ADMISSION_SLOTS;
    policy.target_operational_carriers = 1;
    for (int attempt = 0; attempt < 2; ++attempt) {
        BOOST_CHECK(!RunAutomaticCarrierReplenishment(m_wallet, policy, 0, 1, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_POOL_WAITING_FUNDS");
        BOOST_CHECK(m_wallet.mapWallet.empty());
        ProviderMaintenanceLedger ledger;
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
        BOOST_REQUIRE_EQUAL(ledger.records.size(), 2U);
        const auto& record = ledger.records.back();
        BOOST_CHECK(record.state == ProviderMaintenanceState::PLANNED);
        BOOST_CHECK(record.transaction_id.IsNull());
        BOOST_CHECK_EQUAL(record.actual_fee.value, 0);
        if (attempt == 0) operation_id = record.operation_id;
        else BOOST_CHECK(record.operation_id == operation_id);
    }
    // Drained operational capacity must not publish or renew an announcement,
    // regardless of the separate admission reserves or old directory entry.
    WalletContext context;
    ProviderReadiness readiness;
    readiness.errors = {"PAYMASTER_OPERATIONAL_SLOT_MISSING"};
    BOOST_CHECK(!PublishCurrentProviderAnnouncement(m_wallet, context, readiness, 2000, nullptr, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
}

BOOST_AUTO_TEST_CASE(finite_setup_revocation_survives_refill_pruning_and_reopen)
{
    ScopedRefillTxIndex txindex{m_node};
    ScopedPaymasterMockTime clock{2000};
    CWallet provider{m_node.chain.get(), "finite-setup", CreateMockableWalletDatabase()};
    {
        LOCK(provider.cs_wallet);
        provider.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider.SetupDescriptorScriptPubKeyMans();
        provider.SetBroadcastTransactions(true);
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(provider, "Finite setup", 1000, identity, error));
    ProviderPolicy offer;
    offer.funding_models = FUNDING_MODEL_SPONSORED;
    offer.min_payment = DDCents{100};
    offer.max_payment = DDCents{100000};
    offer.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(provider, offer, 1001, error));
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    paymaster_app::PoolPreparationParameters parameters;
    parameters.admission = 3;
    parameters.operational = 1;
    const auto preview = paymaster_app::PreparePaymasterPool(context, provider, parameters);
    parameters.plan_id = preview.plan_id;
    parameters.execute = true;
    BOOST_CHECK(paymaster_app::PreparePaymasterPool(context, provider, parameters).accepted);
    // Exact accepted replay retains one command and never advances its epoch.
    BOOST_CHECK(paymaster_app::PreparePaymasterPool(context, provider, parameters).accepted);
    WalletBatch batch{provider.GetDatabase()};
    ProviderSetupAuthorization authorization;
    BOOST_REQUIRE(batch.ReadPaymasterSetupAuthorizationWithStatus(authorization) == DatabaseReadStatus::FOUND);
    BOOST_CHECK_EQUAL(authorization.generation, 1U);
    parameters.cancel = true;
    {
        ProviderMaintenanceLedger pending;
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(pending));
        BOOST_REQUIRE(!pending.records.empty() && !pending.records.front().outputs.empty());
        CMutableTransaction lost_reply;
        lost_reply.vin.emplace_back(COutPoint{GetRandHash(), 0});
        lost_reply.vout.emplace_back(1, pending.records.front().outputs.front().script_pub_key);
        const auto transaction = MakeTransactionRef(lost_reply);
        BOOST_REQUIRE(provider.AddToWallet(transaction, TxStateInactive{}));
        const auto before = GetMockableDatabase(provider).m_records;
        BOOST_CHECK_EXCEPTION(paymaster_app::PreparePaymasterPool(context, provider, parameters), ApplicationError,
            [](const auto& e) { return e.code == "PAYMASTER_MAINTENANCE_SIGNED_OR_AMBIGUOUS"; });
        BOOST_CHECK(GetMockableDatabase(provider).m_records == before);
        provider.mapWallet.erase(transaction->GetHash()); // Synthetic partial-output evidence only.
    }
    BOOST_CHECK(paymaster_app::PreparePaymasterPool(context, provider, parameters).cancelled);
    parameters.cancel = false;
    BOOST_REQUIRE(batch.ReadPaymasterSetupAuthorizationWithStatus(authorization) == DatabaseReadStatus::FOUND);
    BOOST_CHECK(authorization.revoked);
    BOOST_CHECK_EXCEPTION(paymaster_app::PreparePaymasterPool(context, provider, parameters), ApplicationError,
        [](const ApplicationError& e) { return e.code == "PAYMASTER_POOL_PLAN_CANCELLED"; });

    SetMockTime(100000);
    ProviderLiquidityPolicy policy;
    policy.automatic_replenishment = policy.paid_maintenance_approved = true;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{10000000};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{20000000};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{30000000};
    policy.updated_at = 1000;
    provider.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
    const auto disabled = GetMockableDatabase(provider).m_records;
    BOOST_CHECK(!paymaster_app::RunAutomaticDGBReplenishment(provider, policy, 3, 1, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_DISABLED");
    BOOST_CHECK(GetMockableDatabase(provider).m_records == disabled);
    // Reach real recurring admission/pruning and the failed funding path.
    policy.updated_at = GetTime();
    ApproveRefillExecution(provider, policy, FundingModel::SPONSORED);
    BOOST_CHECK(!paymaster_app::RunAutomaticDGBReplenishment(provider, policy, 3, 1, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_POOL_WAITING_DGB");
    ProviderMaintenanceLedger ledger;
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE_EQUAL(ledger.records.size(), 1U);
    BOOST_CHECK(!ledger.records.front().IsPreparation());
    BOOST_CHECK(provider.mapWallet.empty());
    SetMockTime(3000); // Neither pruning nor a clock rollback resurrects P.
    BOOST_CHECK_EXCEPTION(paymaster_app::PreparePaymasterPool(context, provider, parameters), ApplicationError,
        [](const ApplicationError& e) { return e.code == "PAYMASTER_POOL_PLAN_CANCELLED"; });
    CWallet reopened{m_node.chain.get(), "finite-setup-reopen", DuplicateMockDatabase(provider.GetDatabase())};
    BOOST_REQUIRE(reopened.LoadWallet() == DBErrors::LOAD_OK);
    BOOST_CHECK_EXCEPTION(paymaster_app::PreparePaymasterPool(context, reopened, parameters), ApplicationError,
        [](const ApplicationError& e) { return e.code == "PAYMASTER_POOL_PLAN_CANCELLED"; });
    parameters.execute = false;
    parameters.plan_id.reset();
    const auto fresh = paymaster_app::PreparePaymasterPool(context, reopened, parameters);
    BOOST_CHECK(fresh.plan_id != preview.plan_id);
}

BOOST_AUTO_TEST_CASE(finite_setup_admits_after_full_terminal_history_without_recurring_approval)
{
    ScopedPaymasterMockTime clock{100000};
    CWallet provider{m_node.chain.get(), "finite-setup", CreateMockableWalletDatabase()};
    {
        LOCK(provider.cs_wallet);
        provider.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(provider, "Finite history", 1000, identity, error));
    ProviderPolicy offer;
    offer.funding_models = FUNDING_MODEL_SPONSORED;
    offer.min_payment = DDCents{100};
    offer.max_payment = DDCents{100000};
    offer.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(provider, offer, 1001, error));
    ProviderMaintenanceLedger ledger;
    for (uint32_t index{1}; index <= 256; ++index) {
        ProviderMaintenanceRecord record;
        record.operation_id = uint256S(strprintf("%064x", index));
        record.plan_id = uint256S("f1");
        record.kind = ProviderMaintenanceKind::PREPARE_DGB;
        record.state = ProviderMaintenanceState::RELEASED;
        record.maximum_fee = DGBSatoshis{10000000};
        record.preparation_authorization = uint256S("f2");
        record.preparation_request = uint256S("f3");
        record.created_at = record.updated_at = 1000;
        ProviderMaintenanceOutput output;
        output.asset = PoolAsset::DGB;
        output.script_pub_key = identity.identity_script;
        output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        record.outputs = {output};
        ledger.records.push_back(record);
    }
    WalletBatch batch{provider.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    paymaster_app::PoolPreparationParameters parameters;
    parameters.admission = 3;
    parameters.operational = 1;
    parameters.plan_id = paymaster_app::PreparePaymasterPool(context, provider, parameters).plan_id;
    parameters.execute = true;
    BOOST_CHECK(paymaster_app::PreparePaymasterPool(context, provider, parameters).accepted);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE_EQUAL(ledger.records.size(), 1U);
    BOOST_CHECK(ledger.records.front().plan_id == *parameters.plan_id);
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::PLANNED);
    BOOST_CHECK(!batch.HasPaymasterLiquidityPolicy());
}

BOOST_AUTO_TEST_CASE(finite_setup_authority_and_history_commit_atomically)
{
    ScopedPaymasterMockTime clock{2000};
    CWallet provider{m_node.chain.get(), "finite-setup", CreateMockableWalletDatabase()};
    {
        LOCK(provider.cs_wallet);
        provider.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider.SetupDescriptorScriptPubKeyMans();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(provider, "Atomic finite setup", 1000, identity, error));
    ProviderPolicy offer;
    offer.funding_models = FUNDING_MODEL_SPONSORED;
    offer.min_payment = DDCents{100};
    offer.max_payment = DDCents{100000};
    offer.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(provider, offer, 1001, error));
    Manager manager{true};
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    context.paymaster = &manager;
    paymaster_app::PoolPreparationParameters parameters;
    parameters.admission = 3;
    parameters.operational = 1;
    parameters.plan_id = paymaster_app::PreparePaymasterPool(context, provider, parameters).plan_id;
    parameters.execute = true;
    auto& database = GetMockableDatabase(provider);
    {
        PaymasterFinalCommitFailure failure{database};
        BOOST_CHECK_EXCEPTION(paymaster_app::PreparePaymasterPool(context, provider, parameters), ApplicationError,
            [](const ApplicationError& e) { return e.code == "PAYMASTER_DATABASE_COMMIT"; });
        BOOST_REQUIRE(failure.Armed());
    }
    BOOST_REQUIRE(database.m_records.count(PaymasterCheckpointIntentKey()));
    WalletBatch batch{database};
    ProviderSetupAuthorization authorization;
    ProviderMaintenanceLedger ledger;
    BOOST_CHECK(batch.ReadPaymasterSetupAuthorizationWithStatus(authorization) == DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK(batch.ReadPaymasterMaintenanceLedgerWithStatus(ledger) == DatabaseReadStatus::NOT_FOUND);
    BOOST_CHECK(provider.mapWallet.empty());
    // The checkpoint advances before backend commit and retains its guard.
    BOOST_CHECK(!CheckPaymasterProviderRestoreGuard(provider, error));
}

BOOST_AUTO_TEST_CASE(setup_generation_and_journal_versions_fail_closed)
{
    WalletBatch batch{m_wallet.GetDatabase()};
    ProviderMaintenanceLedger ledger;
    ledger.version = 1; // Authentic old journal remains readable.
    auto& database = GetMockableDatabase(m_wallet);
    BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_MAINTENANCE_LEDGER, ledger));
    ProviderMaintenanceLedger loaded;
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(loaded));
    BOOST_CHECK_EQUAL(loaded.version, 1);
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(loaded));
    BOOST_CHECK_EQUAL(loaded.version, ProviderMaintenanceLedger::CURRENT_VERSION);
    ProviderSetupAuthorization authorization;
    BOOST_REQUIRE(batch.ReadPaymasterSetupAuthorizationWithStatus(authorization) == DatabaseReadStatus::FOUND);
    const auto intact = database.m_records;
    for (int scenario = 0; scenario < 4; ++scenario) {
        database.m_records = intact;
        if (scenario == 0) {
            BOOST_REQUIRE(database.MakeBatch()->Erase(DBKeys::PAYMASTER_SETUP_AUTHORIZATION));
        } else if (scenario == 1) {
            auto future = authorization;
            ++future.version;
            BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_SETUP_AUTHORIZATION, future));
        } else if (scenario == 2) {
            auto future = loaded;
            future.version = ProviderMaintenanceLedger::CURRENT_VERSION + 1;
            BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_MAINTENANCE_LEDGER, future));
        } else {
            auto invalid = authorization;
            invalid.generation = 1;
            invalid.plan_id = uint256::ONE;
            BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_SETUP_AUTHORIZATION, invalid));
        }
        const auto corrupted = database.m_records;
        BOOST_CHECK(!batch.ReadPaymasterMaintenanceLedger(loaded));
        BOOST_CHECK(!batch.WritePaymasterMaintenanceLedger(ledger));
        BOOST_CHECK(database.m_records == corrupted);
    }
    database.m_records = intact;
}

BOOST_AUTO_TEST_CASE(partial_dgb_refill_funds_whole_slots_and_preserves_recovery)
{
    ScopedRefillTxIndex txindex{m_node};
    using namespace paymaster_rpc::internal;
    ScopedPaymasterMockTime clock{2000};
    PaymasterBroadcastChain broadcast_chain{*m_node.chain};
    CWallet wallet{&broadcast_chain, "partial_dgb_refill_funds_whole_slots_and_preserves_recovery", CreateMockableWalletDatabase()};
    wallet.LoadWallet();
    LOCK(wallet.cs_wallet);
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    wallet.SetupDescriptorScriptPubKeyMans();
    wallet.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
    wallet.SetBroadcastTransactions(true);
    wallet.m_pay_tx_fee = CFeeRate{10000000};
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Partial refill", 1000, identity, error));
    const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "partial refill test");
    BOOST_REQUIRE(destination);
    const auto script = GetScriptForDestination(*destination);
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
    funding.vout.emplace_back(30000000, script);
    for (int i = 0; i < 3; ++i) funding.vout.emplace_back(MIN_ADMISSION_DGB_SATOSHIS, script);
    funding.vout.emplace_back(20000000, script);
    funding.vout.emplace_back(20000001, script);
    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
        TxStateConfirmed{Params().GenesisBlock().GetHash(), 0, 0}));
    for (uint32_t i : {4U, 5U}) BOOST_REQUIRE(wallet.LockCoin({funding.GetHash(), i}));
    std::vector<ProviderPoolEntry> pool;
    for (uint32_t i = 1; i < 4; ++i) {
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{funding.GetHash(), i};
        entry.purpose = PoolPurpose::ADMISSION;
        entry.script_pub_key = script;
        entry.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        entry.confirmation_height = 1;
        entry.updated_at = 1000;
        pool.push_back(entry);
    }
    WalletBatch batch{wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
    ProviderPolicy offer;
    offer.funding_models = FUNDING_MODEL_SPONSORED;
    offer.min_payment = DDCents{100};
    offer.max_payment = DDCents{100000};
    offer.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(batch.WritePaymasterPolicy(offer));
    ProviderLiquidityPolicy policy;
    policy.paid_maintenance_approved = true;
    policy.target_operational_dgb = 3;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{10000000};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{20000000};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{30000000};
    policy.updated_at = 1000;
    ApproveRefillExecution(wallet, policy, FundingModel::SPONSORED);
    ProviderReadiness readiness;
    readiness.have_policy = readiness.have_liquidity_policy = true;
    readiness.policy = offer;
    readiness.liquidity_policy = policy;
    readiness.pool_entries = pool;
    const auto status = ProviderLiquidityStatusToJSON(readiness, 2000, &wallet);
    const auto& capital = status.find_value("refill_funding");
    BOOST_CHECK_EQUAL(capital.find_value("required_dgb_satoshis").getInt<int64_t>(), 60000000);
    BOOST_CHECK_EQUAL(capital.find_value("available_dgb_satoshis").getInt<int64_t>(), 30000000);
    BOOST_CHECK_EQUAL(capital.find_value("shortfall_dgb_satoshis").getInt<int64_t>(), 30000000);

    // A previous fixed-fee slot at the cap cannot guarantee change when
    // the provider switches to variable fees with that same cap.
    auto estimated = readiness;
    estimated.policy.version = ProviderPolicy::ESTIMATED_VERSION;
    auto old_slot = pool.front();
    old_slot.outpoint = COutPoint{uint256::ONE, 4};
    old_slot.purpose = PoolPurpose::OPERATIONAL;
    old_slot.dgb_value = offer.maximum_network_fee;
    estimated.pool_entries.push_back(old_slot);
    const auto required = MinimumProviderOperationalDGBValue(estimated.policy);
    BOOST_REQUIRE(required > old_slot.dgb_value.value);
    const auto estimated_status = ProviderLiquidityStatusToJSON(estimated, 2000, &wallet);
    BOOST_CHECK_EQUAL(estimated_status.find_value("operational_dgb").find_value("ready").getInt<int>(), 0);
    BOOST_CHECK_EQUAL(estimated_status.find_value("operational_dgb").find_value("missing").getInt<int>(), 3);
    BOOST_CHECK_EQUAL(estimated_status.find_value("refill_funding").find_value("required_dgb_satoshis").getInt<int64_t>(), 3 * required);

    // A stale automatic tick must not allocate a destination or hold fee
    // budget after a switch to manual mode, even with a paid refill policy.
    ProviderSettings settings;
    BOOST_REQUIRE(batch.ReadPaymasterSettings(settings));
    settings.operation_mode = ProviderOperationMode::MANUAL;
    BOOST_REQUIRE(batch.WritePaymasterSettings(settings));
    const auto manual_records = GetMockableDatabase(wallet).m_records;
    BOOST_CHECK(!RunAutomaticDGBReplenishment(wallet, policy, 0, 3, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MANUAL_PROCESSING");
    BOOST_CHECK(GetMockableDatabase(wallet).m_records == manual_records);
    settings.operation_mode = ProviderOperationMode::AUTOMATIC;
    BOOST_REQUIRE(batch.WritePaymasterSettings(settings));

    // A lower transaction fee ceiling must still stop even a smaller refill.
    auto low_fee = policy;
    low_fee.maximum_maintenance_fee_per_transaction = DGBSatoshis{1};
    BOOST_CHECK(!RunAutomaticDGBReplenishment(wallet, low_fee, 0, 3, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_FEE_EXCEEDED");
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);

    // Both the exact slot principal and one satoshi above it fall short
    // after fees. Retry must keep the original reservation until
    // at least one whole slot can be funded.
    ProviderMaintenanceLedger ledger;
    uint256 waiting_id;
    BOOST_REQUIRE(wallet.LockCoin({funding.GetHash(), 0}));
    for (uint32_t i : {4U, 5U}) {
        BOOST_REQUIRE(wallet.UnlockCoin({funding.GetHash(), i}));
        BOOST_CHECK(!RunAutomaticDGBReplenishment(wallet, policy, 0, 3, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_POOL_WAITING_DGB");
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
        BOOST_REQUIRE(!ledger.records.empty());
        const auto& waiting = ledger.records.back();
        if (waiting_id.IsNull()) waiting_id = waiting.operation_id;
        BOOST_CHECK(waiting.operation_id == waiting_id);
        BOOST_CHECK(waiting.state == ProviderMaintenanceState::PLANNED);
        BOOST_CHECK_EQUAL(waiting.outputs.size(), 3U);
        BOOST_CHECK_EQUAL(waiting.actual_fee.value, 0);
        BOOST_CHECK(waiting.transaction_id.IsNull());
        BOOST_CHECK(broadcast_chain.submissions.empty());
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
        BOOST_REQUIRE(wallet.LockCoin({funding.GetHash(), i}));
    }
    BOOST_REQUIRE(wallet.UnlockCoin({funding.GetHash(), 0}));
    // The final one-slot probe now reaches the wallet's hard fee limit.
    // A specific construction failure must replace the initial shortfall.
    const auto fee_limit = wallet.m_default_max_tx_fee;
    wallet.m_default_max_tx_fee = 1;
    BOOST_CHECK(!RunAutomaticDGBReplenishment(wallet, policy, 0, 3, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_LIQUIDITY_REPLENISHMENT_FAILED");
    BOOST_CHECK(broadcast_chain.submissions.empty());
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
    wallet.m_default_max_tx_fee = fee_limit;
    wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
    const auto before_stale_refill = GetMockableDatabase(wallet).m_records;
    BOOST_CHECK(!RunAutomaticDGBReplenishment(wallet, policy, 0, 3, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_SYNCING");
    BOOST_CHECK(GetMockableDatabase(wallet).m_records == before_stale_refill);
    wallet.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
    BOOST_REQUIRE_MESSAGE(RunAutomaticDGBReplenishment(wallet, policy, 0, 3, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    const auto counts = CountLiquiditySlots(pool, PoolPurpose::OPERATIONAL, PoolAsset::DGB, 3, 20000000);
    BOOST_CHECK_EQUAL(counts.ready, 0U);
    BOOST_CHECK_EQUAL(counts.pending, 1U);
    BOOST_CHECK_EQUAL(counts.missing, 2U);
    readiness.pool_entries = pool;
    const auto partial_status = ProviderLiquidityStatusToJSON(readiness, 2000, &wallet);
    BOOST_CHECK_EQUAL(partial_status.find_value("maintenance_state").get_str(), "waiting_for_liquidity_confirmation");
    BOOST_CHECK_EQUAL(partial_status.find_value("refill_funding").find_value("required_dgb_satoshis").getInt<int64_t>(), 40000000);
    BOOST_REQUIRE_EQUAL(pool.size(), 4U);
    BOOST_CHECK_EQUAL(pool.back().dgb_value.value, 20000000); // A whole slot, never 0.10 DGB fragments.
    for (uint32_t i = 1; i < 4; ++i) BOOST_CHECK(!wallet.IsSpent(COutPoint{funding.GetHash(), i}));

    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    auto& partial = ledger.records.back();
    BOOST_CHECK(partial.operation_id != waiting_id); // Reduced plan replaces the full reservation.
    BOOST_REQUIRE(partial.state == ProviderMaintenanceState::BROADCAST);
    BOOST_REQUIRE_EQUAL(partial.outputs.size(), 1U);
    BOOST_CHECK_EQUAL(partial.outputs.front().dgb_value.value, 20000000);
    BOOST_CHECK(partial.actual_fee.value > 0 && partial.actual_fee.value <= partial.maximum_fee.value);
    const auto txid = partial.transaction_id;
    // Recover a lost journal receipt from the exact smaller durable plan.
    partial.state = ProviderMaintenanceState::PLANNED;
    partial.transaction_id.SetNull();
    partial.actual_fee = DGBSatoshis{0};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    for (int retry = 0; retry < 2; ++retry) {
        size_t recovered{0};
        BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(wallet, recovered, error), error);
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
        BOOST_CHECK(ledger.records.back().transaction_id == txid);
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
        BOOST_CHECK_EQUAL(pool.size(), 4U);
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 2U);
    }

    // After confirmation, new funding may fill the remaining two whole slots,
    // but the first batch's actual cost still counts against the rolling limit.
    // Height 0 is genesis and can never hold a provider output, so a slot
    // confirmed there is never ready.
    wallet.mapWallet.at(txid).m_state = TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0};
    size_t reconciled{0};
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(wallet, reconciled, error), error);
    CMutableTransaction additional;
    additional.vin.emplace_back(COutPoint{uint256::ONE, 1});
    additional.vout.emplace_back(50000000, script);
    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(additional),
        TxStateConfirmed{Params().GenesisBlock().GetHash(), 0, 0}));
    auto limited = policy;
    limited.maximum_maintenance_fee_per_hour = limited.maximum_maintenance_fee_per_transaction;
    BOOST_CHECK(!RunAutomaticDGBReplenishment(wallet, limited, 0, 2, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_LIMIT_EXHAUSTED");
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 3U);
    BOOST_REQUIRE_MESSAGE(RunAutomaticDGBReplenishment(wallet, policy, 0, 2, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    const auto continued = CountLiquiditySlots(pool, PoolPurpose::OPERATIONAL, PoolAsset::DGB, 3, 20000000);
    BOOST_CHECK_EQUAL(continued.ready, 1U);
    BOOST_CHECK_EQUAL(continued.pending, 2U);
    BOOST_CHECK_EQUAL(continued.missing, 0U);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_REQUIRE_EQUAL(ledger.records.back().outputs.size(), 2U);
    for (const auto& output : ledger.records.back().outputs) BOOST_CHECK_EQUAL(output.dgb_value.value, 20000000);
    for (uint32_t i = 1; i < 4; ++i) BOOST_CHECK(!wallet.IsSpent(COutPoint{funding.GetHash(), i}));
    BOOST_CHECK(!broadcast_chain.submissions.empty());
    for (const auto& submission : broadcast_chain.submissions) {
        BOOST_CHECK(submission.relay);
        BOOST_CHECK(wallet.mapWallet.count(submission.tx->GetHash()) != 0);
        BOOST_CHECK(submission.tx->GetWitnessHash() == wallet.mapWallet.at(submission.tx->GetHash()).tx->GetWitnessHash());
    }
}

BOOST_AUTO_TEST_CASE(carrier_refill_fences_only_after_exact_construction)
{
    ScopedRefillTxIndex txindex{m_node};
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    for (const int failure_stage : {0, 1, 2}) {
        const bool fail_after_commit = failure_stage != 0;
        PaymasterBroadcastChain broadcast_chain{*m_node.chain};
        CWallet wallet{&broadcast_chain, fail_after_commit ? "refill-after-commit" : "refill-before-commit", CreateMockableWalletDatabase()};
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        wallet.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
        wallet.SetBroadcastTransactions(true);
        wallet.EnsureDDWallet();
        auto* dd_wallet = wallet.GetDDWallet();
        BOOST_REQUIRE(dd_wallet);
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Carrier fence", 1000, identity, error));
        const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "carrier fence funding");
        BOOST_REQUIRE(destination);
        const CScript script = GetScriptForDestination(*destination);
        CMutableTransaction funding;
        funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
        funding.vout.emplace_back(COIN, script);
        funding.vout.emplace_back(0, script);
        BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
            TxStateConfirmed{Params().GenesisBlock().GetHash(), 0, 0}));
        const COutPoint fee_input{funding.GetHash(), 0};
        dd_wallet->AddDDUTXO(COutPoint{funding.GetHash(), 1}, 100);
        BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.WriteDDUTXO(COutPoint{funding.GetHash(), 1}, 100));
        ProviderLiquidityPolicy policy;
        policy.paid_maintenance_approved = true;
        policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
        policy.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
        policy.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
        policy.updated_at = 1000;
        ApproveRefillExecution(wallet, policy, FundingModel::USER_PAID);
        auto& database = GetMockableDatabase(wallet);
        DataStream maintenance_key, transaction_prefix;
        maintenance_key << DBKeys::PAYMASTER_MAINTENANCE_LEDGER;
        transaction_prefix << DBKeys::TX;
        bool invalidated{false}, committed{false};
        database.m_on_write = [&](Span<const std::byte> key) {
            if (key.size() >= transaction_prefix.size() &&
                std::equal(transaction_prefix.begin(), transaction_prefix.end(), key.begin())) committed = true;
            if (fail_after_commit || invalidated || key.size() != maintenance_key.size() ||
                !std::equal(key.begin(), key.end(), maintenance_key.begin())) return;
            ProviderMaintenanceLedger ledger;
            if (WalletBatch{database}.ReadPaymasterMaintenanceLedger(ledger) &&
                ledger.records.size() == 2 && ledger.records.back().outputs.size() == 1) {
                // Partial funding has already selected exact fee inputs. A
                // manual lock before execution must remain a harmless veto.
                invalidated = true;
                wallet.LockCoin(fee_input);
            }
        };
        database.m_refuse_write = [&](Span<const std::byte> key) {
            if (failure_stage == 2) return key.size() >= transaction_prefix.size() &&
                std::equal(transaction_prefix.begin(), transaction_prefix.end(), key.begin());
            return failure_stage == 1 && committed && key.size() == maintenance_key.size() &&
                std::equal(key.begin(), key.end(), maintenance_key.begin());
        };
        const size_t transactions_before = wallet.mapWallet.size();
        bool replenished{false};
        try {
            replenished = paymaster_app::RunAutomaticCarrierReplenishment(wallet, policy, 2, 0, error);
        } catch (const std::runtime_error&) {
            BOOST_REQUIRE_EQUAL(failure_stage, 2);
        }
        database.m_on_write = {};
        database.m_refuse_write = {};
        if (failure_stage == 1) BOOST_CHECK_EQUAL(broadcast_chain.submissions.size(), 1U);
        else BOOST_CHECK(broadcast_chain.submissions.empty());
        BOOST_CHECK(!replenished);
        PaymasterCheckpoint checkpoint;
        BOOST_REQUIRE(database.MakeBatch()->Read(std::string{"pmcheckpoint"}, checkpoint));
        if (fail_after_commit) {
            BOOST_CHECK_EQUAL(committed, failure_stage == 1);
            BOOST_CHECK_EQUAL(wallet.mapWallet.size(), transactions_before + 1);
            BOOST_CHECK_EQUAL(checkpoint.pending, 1);
            BOOST_CHECK(!CheckPaymasterProviderRestoreGuard(wallet, error));
            BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_CHECKPOINT_INCOMPLETE_OPERATION");
            PaymasterMaintenanceExecution pending;
            BOOST_REQUIRE(WalletBatch{database}.ReadPaymasterMaintenanceExecutionWithStatus(pending) == DatabaseReadStatus::FOUND);
            BOOST_REQUIRE_EQUAL(pending.legs.size(), 1U);
            std::set<COutPoint> protected_inputs;
            BOOST_REQUIRE(GetPaymasterProviderPoolInputs(wallet, protected_inputs) == DatabaseReadStatus::FOUND);
            BOOST_CHECK(protected_inputs.count(fee_input));
            BOOST_CHECK(protected_inputs.count(COutPoint{funding.GetHash(), 1}));
            if (failure_stage == 2) {
                // The native wallet entry survived a failed WriteTx only in
                // memory. Same-process recovery must persist it before the
                // journal can disappear; presence in mapWallet is not proof.
                CWallet retry{&broadcast_chain, "refill-write-retry", DuplicateMockDatabase(database)};
                BOOST_REQUIRE(retry.LoadWallet() == DBErrors::LOAD_OK);
                retry.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
                retry.EnsureDDWallet();
                retry.SetBroadcastTransactions(true);
                auto& retry_db = GetMockableDatabase(retry);
                retry_db.m_refuse_write = [&](Span<const std::byte> key) {
                    return key.size() >= transaction_prefix.size() &&
                        std::equal(transaction_prefix.begin(), transaction_prefix.end(), key.begin());
                };
                BOOST_CHECK(!paymaster_app::ResumeProviderMaintenanceTransactions(retry, error));
                BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_RECOVERY_TRANSACTION_COMMIT");
                BOOST_CHECK(WalletBatch{retry_db}.ReadPaymasterMaintenanceExecutionWithStatus(pending) == DatabaseReadStatus::FOUND);
                retry_db.m_refuse_write = {};
                BOOST_REQUIRE_MESSAGE(paymaster_app::ResumeProviderMaintenanceTransactions(retry, error), error);
                BOOST_CHECK_EQUAL(retry.mapWallet.size(), transactions_before + 1);
                BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(retry, error), error);
                BOOST_CHECK(WalletBatch{retry_db}.ReadPaymasterMaintenanceExecutionWithStatus(pending) == DatabaseReadStatus::NOT_FOUND);
                for (const auto& [hash, saved] : retry.mapWallet)
                    BOOST_CHECK(retry_db.MakeBatch()->Exists(std::make_pair(DBKeys::TX, hash)));
                continue;
            }
            const auto exact_transaction = pending.legs.front().transaction;
            const auto stale_rows = database.m_records;
            CWallet reopened{&broadcast_chain, "refill-recovery", DuplicateMockDatabase(database)};
            BOOST_REQUIRE(reopened.LoadWallet() == DBErrors::LOAD_OK);
            reopened.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
            reopened.EnsureDDWallet();
            reopened.SetBroadcastTransactions(true);
            // Future/corrupt journals and edits to the accounting transition
            // cannot use the genuine external checkpoint to gain authority.
            auto changed = pending;
            changed.legs.front().fee.value++;
            BOOST_REQUIRE(reopened.GetDatabase().MakeBatch()->Write(std::string{"pmnativeexec"}, changed));
            const auto tampered = GetMockableDatabase(reopened).m_records;
            BOOST_CHECK(!paymaster_app::ResumeProviderMaintenanceTransactions(reopened, error));
            BOOST_CHECK(GetMockableDatabase(reopened).m_records == tampered);
            BOOST_REQUIRE(reopened.GetDatabase().MakeBatch()->Write(std::string{"pmnativeexec"}, uint16_t{65535}));
            BOOST_CHECK(!paymaster_app::ResumeProviderMaintenanceTransactions(reopened, error));
            BOOST_REQUIRE(reopened.GetDatabase().MakeBatch()->Write(std::string{"pmnativeexec"}, pending));
            {
                const auto hash = broadcast_chain.submissions.front().tx->GetHash();
                auto& saved = reopened.mapWallet.at(hash);
                const auto state = saved.m_state;
                for (const TxState& failure : {TxState{TxStateInactive{true}}, TxState{TxStateConflicted{uint256::ONE, 1}}}) {
                    saved.m_state = failure;
                    const auto before = GetMockableDatabase(reopened).m_records;
                    BOOST_CHECK(!paymaster_app::ResumeProviderMaintenanceTransactions(reopened, error));
                    BOOST_CHECK_EQUAL(error, "PAYMASTER_MAINTENANCE_RECOVERY_TRANSACTION_CONFLICT");
                    // Conflict discovery may save its scan position; that
                    // progress grants no authority. Nothing else may change.
                    BOOST_CHECK(WithoutConflictScanProgress(GetMockableDatabase(reopened).m_records) ==
                                WithoutConflictScanProgress(before));
                }
                saved.m_state = state;
            }
            BOOST_REQUIRE_MESSAGE(paymaster_app::ResumeProviderMaintenanceTransactions(reopened, error), error);
            BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(reopened, error), error);
            BOOST_CHECK(WalletBatch{reopened.GetDatabase()}.ReadPaymasterMaintenanceExecutionWithStatus(pending) == DatabaseReadStatus::NOT_FOUND);
            BOOST_CHECK_EQUAL(reopened.mapWallet.size(), transactions_before + 1);
            ProviderMaintenanceLedger recovered;
            BOOST_REQUIRE(WalletBatch{reopened.GetDatabase()}.ReadPaymasterMaintenanceLedger(recovered));
            const auto executed = std::find_if(recovered.records.begin(), recovered.records.end(),
                [](const auto& record) { return !record.transaction_id.IsNull(); });
            BOOST_REQUIRE(executed != recovered.records.end());
            const auto transaction = reopened.mapWallet.at(executed->transaction_id).tx;
            CDataStream encoded{SER_NETWORK, ::PROTOCOL_VERSION};
            encoded << *transaction;
            const auto bytes = MakeUCharSpan(encoded);
            BOOST_CHECK(std::vector<unsigned char>(bytes.begin(), bytes.end()) == exact_transaction);
            BOOST_CHECK(executed->state == ProviderMaintenanceState::BROADCAST);
            const auto complete = GetMockableDatabase(reopened).m_records;
            BOOST_REQUIRE(paymaster_app::ResumeProviderMaintenanceTransactions(reopened, error));
            BOOST_CHECK(GetMockableDatabase(reopened).m_records == complete);
            CWallet stale{&broadcast_chain, "refill-stale-clone", CreateMockableWalletDatabase(stale_rows)};
            const auto stale_before = GetMockableDatabase(stale).m_records;
            BOOST_CHECK(!paymaster_app::ResumeProviderMaintenanceTransactions(stale, error));
            BOOST_CHECK(GetMockableDatabase(stale).m_records == stale_before);
        } else {
            BOOST_CHECK(invalidated);
            BOOST_CHECK(!committed);
            BOOST_CHECK_EQUAL(wallet.mapWallet.size(), transactions_before);
            BOOST_CHECK_EQUAL(checkpoint.pending, 0);
            BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
            wallet.UnlockCoin(fee_input);
            BOOST_REQUIRE_MESSAGE(paymaster_app::RunAutomaticCarrierReplenishment(wallet, policy, 1, 0, error), error);
            BOOST_CHECK_EQUAL(wallet.mapWallet.size(), transactions_before + 1);
            BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
            ProviderMaintenanceLedger ledger;
            WalletBatch batch{database};
            BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
            const auto& record = ledger.records.back();
            BOOST_CHECK(wallet.IsSpent(COutPoint{funding.GetHash(), 1}));
            BOOST_CHECK_EQUAL(dd_wallet->GetDDFromUTXO(COutPoint{funding.GetHash(), 1}), 0);
            CAmount persisted_amount{0};
            BOOST_REQUIRE(batch.ReadDDUTXO(COutPoint{funding.GetHash(), 1}, persisted_amount));
            BOOST_CHECK_EQUAL(persisted_amount, 100); // Retained until confirmation, excluded by IsSpent.
            BOOST_CHECK_EQUAL(dd_wallet->GetTotalDDBalance(), 0);
            BOOST_CHECK_EQUAL(dd_wallet->GetSpendableDDBalance().value(), 0);
            BOOST_CHECK_EQUAL(dd_wallet->GetPendingDDBalance(), 100);
            DDTransaction history;
            BOOST_REQUIRE(batch.ReadDDTransaction(record.transaction_id, history));
            BOOST_CHECK_EQUAL(history.amount, 100);
            BOOST_CHECK(!history.incoming);
            BOOST_CHECK_EQUAL(history.category, "send");
            BOOST_CHECK_EQUAL(history.comment, "Paymaster automatic carrier replenishment");
            BOOST_CHECK(history.address != "multiple" && !history.address.empty());
        }
    }
}

BOOST_AUTO_TEST_CASE(carrier_withdrawal_stale_fee_input_does_not_fence_provider)
{
    // Inject the veto after durable source/budget admission, immediately
    // before the shared execution boundary. Cover DD sources and DGB fees.
    for (const bool lock_carrier : {false, true}) {
        ScopedPaymasterMockTime clock{2000};
        SyncWithValidationInterfaceQueue();
        CWallet wallet{m_node.chain.get(), "withdrawal-stale-fee", CreateMockableWalletDatabase()};
        {
            LOCK(wallet.cs_wallet);
            wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            wallet.SetupDescriptorScriptPubKeyMans();
            wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
            wallet.SetBroadcastTransactions(false);
            wallet.EnsureDDWallet();
        }
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Withdrawal fence", 1000, identity, error));
        ProviderPolicy policy;
        policy.funding_models = FUNDING_MODEL_USER_PAID;
        policy.fee_rate_bps = 50;
        policy.min_payment = DDCents{100};
        policy.max_payment = DDCents{1000000};
        policy.maximum_network_fee = DGBSatoshis{20000000};
        BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 1001, error));
        ProviderLiquidityPolicy liquidity;
        liquidity.target_admission_carriers = 3;
        liquidity.target_operational_carriers = 1;
        liquidity.paid_maintenance_approved = true;
        liquidity.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
        liquidity.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
        liquidity.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
        liquidity.updated_at = 1002;
        BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 1002, error));
        CMutableTransaction funding;
        funding.SetDigiDollarType(::DD_TX_TRANSFER);
        funding.vin.emplace_back(COutPoint{uint256S("f1"), 0});
        funding.vout.emplace_back(COIN, identity.identity_script);
        funding.vout.emplace_back(0, identity.identity_script);
        funding.vout.emplace_back(0, CScript{} << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
            << CScriptNum(::DD_TX_TRANSFER) << CScriptNum(200));
        const COutPoint fee_input{funding.GetHash(), 0};
        ProviderPoolEntry carrier;
        carrier.outpoint = COutPoint{funding.GetHash(), 1};
        carrier.purpose = PoolPurpose::OPERATIONAL;
        carrier.asset = PoolAsset::DD_CARRIER;
        carrier.script_pub_key = identity.identity_script;
        carrier.carrier_value = DDCents{200};
        carrier.confirmation_height = 1;
        carrier.updated_at = 1003;
        {
            LOCK(wallet.cs_wallet);
            BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
                TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
            wallet.GetDDWallet()->AddDDUTXO(carrier.outpoint, 200);
            BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.WriteDDUTXO(carrier.outpoint, 200));
        }
        BOOST_REQUIRE(SetPaymasterProviderPoolEntries(wallet, {carrier}, error));
        WalletContext context;
        context.chain = m_node.chain.get();
        context.args = m_node.args;
        Manager manager{true};
        context.paymaster = &manager;
        paymaster_app::CarrierWithdrawalParameters request;
        const auto preview = paymaster_app::WithdrawPaymasterCarrier(context, wallet, request);
        BOOST_REQUIRE(preview.plan_id);
        request.execute = true;
        request.plan_id = preview.plan_id;
        auto& database = GetMockableDatabase(wallet);
        DataStream maintenance_key;
        maintenance_key << DBKeys::PAYMASTER_MAINTENANCE_LEDGER;
        bool invalidated{false};
        database.m_on_write = [&](Span<const std::byte> key) {
            if (invalidated || key.size() != maintenance_key.size() ||
                !std::equal(key.begin(), key.end(), maintenance_key.begin())) return;
            invalidated = true;
            wallet.LockCoin(lock_carrier ? carrier.outpoint : fee_input);
        };
        BOOST_CHECK_EXCEPTION(paymaster_app::WithdrawPaymasterCarrier(context, wallet, request), ApplicationError,
            [](const ApplicationError& failure) {
                return std::string{failure.what()}.rfind("PAYMASTER_CARRIER_WITHDRAWAL_FAILED", 0) == 0;
            });
        database.m_on_write = {};
        BOOST_CHECK(invalidated);
        {
            LOCK(wallet.cs_wallet);
            BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
            BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
            wallet.UnlockCoin(lock_carrier ? carrier.outpoint : fee_input);
        }
        const auto executed = paymaster_app::WithdrawPaymasterCarrier(context, wallet, request);
        BOOST_CHECK(executed.executed.value_or(false));
        BOOST_CHECK(executed.txid.has_value());
        BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
        {
            LOCK(wallet.cs_wallet);
            auto* dd_wallet = wallet.GetDDWallet();
            BOOST_REQUIRE(dd_wallet);
            BOOST_REQUIRE(executed.txid);
            const auto& transaction = wallet.mapWallet.at(*executed.txid).tx;
            size_t received_outputs{0};
            for (uint32_t index = 0; index < transaction->vout.size(); ++index) {
                if (transaction->vout[index].nValue != 0 || transaction->vout[index].scriptPubKey.IsUnspendable()) continue;
                BOOST_CHECK_EQUAL(dd_wallet->GetDDFromUTXO(COutPoint{*executed.txid, index}), 100);
                CAmount amount{0};
                BOOST_REQUIRE(WalletBatch{database}.ReadDDUTXO(COutPoint{*executed.txid, index}, amount));
                BOOST_CHECK_EQUAL(amount, 100);
                ++received_outputs;
            }
            BOOST_CHECK_EQUAL(received_outputs, 2U);
            BOOST_CHECK(wallet.IsSpent(carrier.outpoint));
            BOOST_CHECK_EQUAL(dd_wallet->GetDDFromUTXO(carrier.outpoint), 0);
            BOOST_CHECK_EQUAL(dd_wallet->GetTotalDDBalance(), 0);
            BOOST_CHECK_EQUAL(dd_wallet->GetSpendableDDBalance().value(), 0);
            BOOST_CHECK_EQUAL(dd_wallet->GetPendingDDBalance(), 200);
            DDTransaction history;
            BOOST_REQUIRE(WalletBatch{database}.ReadDDTransaction(*executed.txid, history));
            BOOST_CHECK(!history.incoming);
            BOOST_CHECK_EQUAL(history.amount, 200);
            BOOST_CHECK_EQUAL(history.category, "send");
            BOOST_CHECK_EQUAL(history.address, "multiple");
            BOOST_CHECK_EQUAL(history.comment, "Paymaster carrier excess withdrawal");
            wallet.mapWallet.at(*executed.txid).m_state = TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0};
            dd_wallet->ProcessTransactionForDD(*transaction, *executed.txid);
            size_t recovered{0};
            BOOST_REQUIRE_MESSAGE(paymaster_app::ReconcileProviderMaintenance(wallet, recovered, error), error);
            BOOST_REQUIRE(WalletBatch{database}.ReadDDTransaction(*executed.txid, history));
            BOOST_CHECK_EQUAL(history.amount, 200);
            BOOST_CHECK_EQUAL(history.address, "multiple");
            BOOST_CHECK_EQUAL(history.comment, "Paymaster carrier excess withdrawal");
            BOOST_CHECK_EQUAL(dd_wallet->GetTotalDDBalance(), 200);
            BOOST_CHECK_EQUAL(dd_wallet->GetSpendableDDBalance().value(), 100);
            BOOST_CHECK_EQUAL(dd_wallet->GetPendingDDBalance(), 0);
            CAmount amount{0};
            BOOST_CHECK(!WalletBatch{database}.ReadDDUTXO(carrier.outpoint, amount));
        }
    }
}

BOOST_AUTO_TEST_CASE(carrier_refill_preserves_multiple_outputs_and_send_history_with_submission)
{
    ScopedRefillTxIndex txindex{m_node};
    ScopedPaymasterMockTime clock{2000};
    PaymasterBroadcastChain broadcast_chain{*m_node.chain};
    CWallet wallet{&broadcast_chain, "carrier_refill_preserves_multiple_outputs_and_send_history_with_submission", CreateMockableWalletDatabase()};
    wallet.LoadWallet();
    LOCK(wallet.cs_wallet);
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    wallet.SetupDescriptorScriptPubKeyMans();
    wallet.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
    wallet.SetBroadcastTransactions(true);
    wallet.EnsureDDWallet();
    auto* dd_wallet = wallet.GetDDWallet();
    BOOST_REQUIRE(dd_wallet);
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Multiple carrier refill", 1000, identity, error));
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
    funding.vout.emplace_back(COIN, identity.identity_script);
    funding.vout.emplace_back(0, identity.identity_script);
    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
        TxStateConfirmed{Params().GenesisBlock().GetHash(), 0, 0}));
    const COutPoint source{funding.GetHash(), 1};
    dd_wallet->AddDDUTXO(source, 200);
    WalletBatch batch{wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WriteDDUTXO(source, 200));
    ProviderLiquidityPolicy policy;
    policy.paid_maintenance_approved = true;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
    policy.updated_at = 1000;
    ApproveRefillExecution(wallet, policy, FundingModel::USER_PAID);
    BOOST_REQUIRE_MESSAGE(paymaster_app::RunAutomaticCarrierReplenishment(wallet, policy, 2, 0, error), error);
    ProviderMaintenanceLedger ledger;
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    const uint256 txid = ledger.records.back().transaction_id;
    const auto transaction = wallet.mapWallet.at(txid).tx;
    std::vector<ProviderPoolEntry> pool;
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    BOOST_REQUIRE_EQUAL(pool.size(), 2U);
    for (const auto& entry : pool) {
        BOOST_CHECK(entry.state == PoolEntryState::PENDING_SUCCESSOR);
        BOOST_CHECK_EQUAL(dd_wallet->GetDDFromUTXO(entry.outpoint), 100);
        CAmount amount{0};
        BOOST_REQUIRE(batch.ReadDDUTXO(entry.outpoint, amount));
        BOOST_CHECK_EQUAL(amount, 100);
    }
    BOOST_CHECK(wallet.IsSpent(source));
    BOOST_CHECK_EQUAL(dd_wallet->GetDDFromUTXO(source), 0);
    BOOST_CHECK_EQUAL(dd_wallet->GetTotalDDBalance(), 0);
    BOOST_CHECK_EQUAL(dd_wallet->GetSpendableDDBalance().value(), 0);
    BOOST_CHECK_EQUAL(dd_wallet->GetPendingDDBalance(), 200);
    CKey owner;
    BOOST_CHECK(dd_wallet->GetOwnerKey(txid, owner));
    DDTransaction history;
    BOOST_REQUIRE(batch.ReadDDTransaction(txid, history));
    BOOST_CHECK(!history.incoming);
    BOOST_CHECK_EQUAL(history.amount, 200);
    BOOST_CHECK_EQUAL(history.category, "send");
    BOOST_CHECK_EQUAL(history.address, "multiple");
    BOOST_CHECK_EQUAL(history.comment, "Paymaster automatic carrier replenishment");
    // A slot confirmed at genesis height 0 is never ready. The wallet must
    // also have processed that height for the DD balance to count it.
    wallet.SetLastBlockProcessed(1, Params().GenesisBlock().GetHash());
    wallet.mapWallet.at(txid).m_state = TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0};
    dd_wallet->ProcessTransactionForDD(*transaction, txid);
    size_t recovered{0};
    BOOST_REQUIRE_MESSAGE(paymaster_app::ReconcileProviderMaintenance(wallet, recovered, error), error);
    BOOST_REQUIRE(batch.ReadDDTransaction(txid, history));
    BOOST_CHECK_EQUAL(history.amount, 200);
    BOOST_CHECK_EQUAL(history.address, "multiple");
    BOOST_CHECK_EQUAL(history.comment, "Paymaster automatic carrier replenishment");
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    BOOST_CHECK_EQUAL(paymaster_app::CountLiquiditySlots(pool, PoolPurpose::ADMISSION, PoolAsset::DD_CARRIER, 2).ready, 2U);
    BOOST_CHECK_EQUAL(dd_wallet->GetTotalDDBalance(), 200);
    BOOST_CHECK_EQUAL(dd_wallet->GetPaymasterReservedDDBalance().value(), 200);
    BOOST_CHECK_EQUAL(dd_wallet->GetSpendableDDBalance().value(), 0);
    BOOST_CHECK_EQUAL(dd_wallet->GetPendingDDBalance(), 0);
    CAmount amount{0};
    BOOST_CHECK(!batch.ReadDDUTXO(source, amount));
    BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
    BOOST_CHECK(!broadcast_chain.submissions.empty());
    for (const auto& submission : broadcast_chain.submissions) {
        BOOST_CHECK(submission.relay);
        BOOST_CHECK(wallet.mapWallet.count(submission.tx->GetHash()) != 0);
        BOOST_CHECK(submission.tx->GetWitnessHash() == wallet.mapWallet.at(submission.tx->GetHash()).tx->GetWitnessHash());
    }
}

BOOST_AUTO_TEST_CASE(finite_carrier_history_survives_reconciliation_restart_and_write_retry)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    for (const size_t output_count : {1U, 2U}) {
        for (const bool fail_history_write : {false, true}) {
            PaymasterBroadcastChain broadcast_chain{*m_node.chain};
            CWallet wallet{&broadcast_chain, "finite-carrier-history", CreateMockableWalletDatabase()};
            BOOST_REQUIRE(wallet.LoadWallet() == DBErrors::LOAD_OK);
            LOCK(wallet.cs_wallet);
            wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            wallet.SetupDescriptorScriptPubKeyMans();
            wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
            wallet.SetBroadcastTransactions(true);
            wallet.EnsureDDWallet();
            auto* dd_wallet = wallet.GetDDWallet();
            BOOST_REQUIRE(dd_wallet);
            ProviderIdentityRecord identity;
            std::string error;
            BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Finite carrier history", 1000, identity, error));
            ProviderLiquidityPolicy policy;
            policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
            policy.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
            policy.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
            policy.updated_at = 1000;
            ApproveRefillExecution(wallet, policy, FundingModel::USER_PAID);
            CMutableTransaction funding;
            funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
            funding.vout.emplace_back(COIN, identity.identity_script);
            funding.vout.emplace_back(0, identity.identity_script);
            BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
                TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
            const CAmount total = 100 * static_cast<CAmount>(output_count);
            const COutPoint source{funding.GetHash(), 1};
            dd_wallet->AddDDUTXO(source, total);
            WalletBatch batch{wallet.GetDatabase()};
            BOOST_REQUIRE(batch.WriteDDUTXO(source, total));
            ProviderMaintenanceRecord operation;
            operation.operation_id = GetRandHash();
            operation.plan_id = GetRandHash();
            operation.kind = ProviderMaintenanceKind::PREPARE_CARRIER;
            operation.maximum_fee = DGBSatoshis{20000000};
            operation.preparation_authorization = paymaster_app::PoolPreparationAuthorization(wallet);
            operation.preparation_request = GetRandHash();
            operation.created_at = operation.updated_at = 1000;
            std::vector<std::pair<CDigiDollarAddress, CAmount>> recipients;
            for (size_t index{0}; index < output_count; ++index) {
                const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "Finite carrier");
                BOOST_REQUIRE(destination);
                ProviderMaintenanceOutput output;
                output.asset = PoolAsset::DD_CARRIER;
                output.script_pub_key = GetScriptForDestination(*destination);
                output.carrier_value = DDCents{100};
                operation.outputs.push_back(output);
                recipients.emplace_back(CDigiDollarAddress{EncodeDigiDollarAddress(*destination)}, 100);
            }
            ProviderMaintenanceLedger ledger;
            ledger.accounting_time_high_water = 1000;
            ledger.records = {operation};
            BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
            DDTransferPlan plan;
            BOOST_REQUIRE_MESSAGE(dd_wallet->PlanFundedDigiDollarTransfer(recipients, plan, error), error);
            const paymaster_app::DDMaintenanceTransfer transfer{plan, operation.outputs.front().script_pub_key,
                "Paymaster carrier pool", output_count > 1};
            auto& database = GetMockableDatabase(wallet);
            DataStream history_prefix;
            history_prefix << DBKeys::DD_TRANSACTION;
            const auto refuse_history = [&](Span<const std::byte> key) {
                return key.size() >= history_prefix.size() &&
                    std::equal(history_prefix.begin(), history_prefix.end(), key.begin());
            };
            if (fail_history_write) database.m_refuse_write = refuse_history;
            std::vector<paymaster_app::ProviderMaintenanceTransaction> transactions;
            const bool executed = paymaster_app::ExecuteProviderMaintenanceTransactions(wallet,
                paymaster_app::FiniteSetupMaintenanceAuthority{operation}, {transfer}, transactions, error);
            database.m_refuse_write = {};
            BOOST_CHECK_EQUAL(executed, !fail_history_write);

            const auto check_history = [&](CWallet& current, const uint256& txid) {
                DDTransaction history;
                BOOST_REQUIRE(WalletBatch{current.GetDatabase()}.ReadDDTransaction(txid, history));
                BOOST_CHECK_EQUAL(history.amount, total);
                BOOST_CHECK_EQUAL(history.category, "send");
                BOOST_CHECK(!history.incoming);
                BOOST_CHECK_EQUAL(history.comment, "Paymaster carrier pool");
                BOOST_CHECK_EQUAL(history.address, output_count > 1 ? "multiple" : recipients.front().first.ToString());
                const auto in_memory = current.GetDDWallet()->GetDDTransactionHistory();
                BOOST_REQUIRE_EQUAL(std::count_if(in_memory.begin(), in_memory.end(), [&](const auto& row) {
                    return row.txid == txid.GetHex() && row.category == "send" && !row.incoming &&
                        row.amount == history.amount && row.address == history.address && row.comment == history.comment;
                }), 1);
            };
            std::optional<PaymasterMaintenanceExecution> interrupted;
            fs::path abandoned;
            if (!fail_history_write) {
                BOOST_REQUIRE_EQUAL(transactions.size(), 1U);
                check_history(wallet, transactions.front().transaction->GetHash());
            } else {
                PaymasterMaintenanceExecution pending;
                BOOST_REQUIRE(batch.ReadPaymasterMaintenanceExecutionWithStatus(pending) == DatabaseReadStatus::FOUND);
                BOOST_CHECK(!CheckPaymasterProviderRestoreGuard(wallet, error));
                interrupted = pending;
                PaymasterCheckpoint checkpoint;
                BOOST_REQUIRE(database.MakeBatch()->Read(std::string{"pmcheckpoint"}, checkpoint));
                const auto path = PaymasterCheckpointPath(pending.genesis_hash, pending.provider_id);
                abandoned = fs::path{path.parent_path()} / fs::PathFromString(checkpoint.token.GetHex() + ".tmp");
                BOOST_REQUIRE(WriteBinaryFile(abandoned, "partial checkpoint"));
            }
            // Reopen both a completed execution and one interrupted while
            // writing DD history. Replay uses the same immutable signed bytes.
            CWallet reopened{&broadcast_chain, "finite-carrier-history-reopen", DuplicateMockDatabase(database)};
            BOOST_REQUIRE(reopened.LoadWallet() == DBErrors::LOAD_OK);
            LOCK(reopened.cs_wallet);
            reopened.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
            reopened.SetBroadcastTransactions(true);
            reopened.EnsureDDWallet();
            BOOST_REQUIRE_MESSAGE(paymaster_app::ResumeProviderMaintenanceTransactions(reopened, error), error);
            WalletBatch reopened_batch{reopened.GetDatabase()};
            BOOST_REQUIRE(reopened_batch.ReadPaymasterMaintenanceLedger(ledger));
            BOOST_REQUIRE_EQUAL(ledger.records.size(), 1U);
            const uint256 txid = ledger.records.front().transaction_id;
            check_history(reopened, txid);
            if (interrupted) {
                BOOST_CHECK(ReadBinaryFile(abandoned) == std::make_pair(true, std::string{"partial checkpoint"}));
                BOOST_REQUIRE_EQUAL(interrupted->legs.size(), 1U);
                CMutableTransaction signed_transaction;
                SpanReader stream{::PROTOCOL_VERSION, interrupted->legs.front().transaction};
                stream >> signed_transaction;
                BOOST_CHECK(txid == signed_transaction.GetHash());
                BOOST_CHECK(reopened.mapWallet.at(txid).tx->GetWitnessHash() == CTransaction{signed_transaction}.GetWitnessHash());
                const auto accounted = (HashWriter{} << ledger).GetHash();
                const auto wallet_transactions = reopened.mapWallet.size();
                BOOST_REQUIRE_MESSAGE(paymaster_app::ResumeProviderMaintenanceTransactions(reopened, error), error);
                BOOST_REQUIRE(reopened_batch.ReadPaymasterMaintenanceLedger(ledger));
                BOOST_CHECK((HashWriter{} << ledger).GetHash() == accounted);
                BOOST_CHECK_EQUAL(reopened.mapWallet.size(), wallet_transactions);
                PaymasterMaintenanceExecution saved;
                BOOST_CHECK(reopened_batch.ReadPaymasterMaintenanceExecutionWithStatus(saved) == DatabaseReadStatus::NOT_FOUND);
            }
            size_t recovered{0};
            BOOST_REQUIRE_MESSAGE(paymaster_app::ReconcileProviderMaintenance(reopened, recovered, error), error);
            check_history(reopened, txid);
            reopened.mapWallet.at(txid).m_state = TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0};
            BOOST_REQUIRE(reopened_batch.WriteTx(reopened.mapWallet.at(txid)));
            reopened.GetDDWallet()->ProcessTransactionForDD(*reopened.mapWallet.at(txid).tx, txid);
            BOOST_REQUIRE_MESSAGE(paymaster_app::ReconcileProviderMaintenance(reopened, recovered, error), error);
            check_history(reopened, txid);
            // Repair the exact historical bug, including a failed repair write.
            // A saved amount/address is not authority for the next reconstruction.
            if (output_count > 1) {
                BOOST_REQUIRE(reopened.GetDDWallet()->RecordPaymasterSendHistory(txid,
                    operation.outputs.front().script_pub_key, total, error, "Paymaster carrier pool", false));
                auto& reopened_database = GetMockableDatabase(reopened);
                reopened_database.m_refuse_write = refuse_history;
                BOOST_CHECK(!paymaster_app::ReconcileProviderMaintenance(reopened, recovered, error));
                DDTransaction unchanged;
                BOOST_REQUIRE(reopened_batch.ReadDDTransaction(txid, unchanged));
                BOOST_CHECK(unchanged.address != "multiple");
                reopened_database.m_refuse_write = {};
                BOOST_REQUIRE_MESSAGE(paymaster_app::ReconcileProviderMaintenance(reopened, recovered, error), error);
                check_history(reopened, txid);
            }
            BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(reopened, error), error);
            BOOST_CHECK_EQUAL(reopened.mapWallet.size(), 2U);
            CWallet confirmed_reopened{&broadcast_chain, "finite-carrier-confirmed-reopen", DuplicateMockDatabase(reopened.GetDatabase())};
            BOOST_REQUIRE(confirmed_reopened.LoadWallet() == DBErrors::LOAD_OK);
            LOCK(confirmed_reopened.cs_wallet);
            confirmed_reopened.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
            confirmed_reopened.EnsureDDWallet();
            BOOST_REQUIRE_MESSAGE(paymaster_app::ReconcileProviderMaintenance(confirmed_reopened, recovered, error), error);
            check_history(confirmed_reopened, txid);
        }
    }
}

BOOST_AUTO_TEST_CASE(partial_carrier_refill_preserves_whole_slots_and_admission_priority)
{
    ScopedRefillTxIndex txindex{m_node};
    using namespace paymaster_rpc::internal;
    ScopedPaymasterMockTime clock{2000};
    PaymasterBroadcastChain broadcast_chain{*m_node.chain};
    CWallet wallet{&broadcast_chain, "partial_carrier_refill_preserves_whole_slots_and_admission_priority", CreateMockableWalletDatabase()};
    wallet.LoadWallet();
    LOCK(wallet.cs_wallet);
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    wallet.SetupDescriptorScriptPubKeyMans();
    wallet.SetLastBlockProcessed(0, Params().GenesisBlock().GetHash());
    wallet.SetBroadcastTransactions(true);
    wallet.EnsureDDWallet();
    auto* dd_wallet = wallet.GetDDWallet();
    BOOST_REQUIRE(dd_wallet);
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Partial carrier refill", 1000, identity, error));
    const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "partial carrier test");
    BOOST_REQUIRE(destination);
    const auto script = GetScriptForDestination(*destination);
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256::ONE, 0});
    funding.vout.emplace_back(COIN, script);
    funding.vout.emplace_back(0, script);
    funding.vout.emplace_back(0, script);
    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
        TxStateConfirmed{Params().GenesisBlock().GetHash(), 0, 0}));
    dd_wallet->AddDDUTXO(COutPoint{funding.GetHash(), 1}, 100);
    dd_wallet->AddDDUTXO(COutPoint{funding.GetHash(), 2}, 100);
    ProviderPoolEntry protected_carrier;
    protected_carrier.outpoint = COutPoint{funding.GetHash(), 2};
    protected_carrier.purpose = PoolPurpose::ADMISSION;
    protected_carrier.asset = PoolAsset::DD_CARRIER;
    protected_carrier.script_pub_key = script;
    protected_carrier.carrier_value = DDCents{100};
    protected_carrier.confirmation_height = 1;
    protected_carrier.updated_at = 1000;
    WalletBatch batch{wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterProviderPool({protected_carrier}));
    ProviderLiquidityPolicy policy;
    policy.paid_maintenance_approved = true;
    policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
    policy.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
    policy.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
    policy.updated_at = 1000;
    ApproveRefillExecution(wallet, policy, FundingModel::USER_PAID);
    policy.target_admission_carriers = 3;
    policy.target_operational_carriers = 1;
    ProviderReadiness readiness;
    readiness.have_policy = readiness.have_liquidity_policy = true;
    BOOST_REQUIRE(GetPaymasterProviderPolicy(wallet, readiness.policy));
    readiness.liquidity_policy = policy;
    readiness.pool_entries = {protected_carrier};
    const auto status = ProviderLiquidityStatusToJSON(readiness, 2000, &wallet);
    const auto& capital = status.find_value("refill_funding");
    BOOST_CHECK_EQUAL(capital.find_value("required_dd_cents").getInt<int64_t>(), 300);
    BOOST_CHECK_EQUAL(capital.find_value("available_dd_cents").getInt<int64_t>(), 100);
    BOOST_CHECK_EQUAL(capital.find_value("shortfall_dd_cents").getInt<int64_t>(), 200);
    // One ordinary DD can fund one complete admission slot; it cannot fund
    // the other missing slots as well or consume the protected carrier.
    const auto wallet_limit = wallet.m_default_max_tx_fee;
    const auto before_rejection = wallet.mapWallet.size();
    wallet.m_default_max_tx_fee = 1;
    BOOST_CHECK(!RunAutomaticCarrierReplenishment(wallet, policy, 2, 1, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_CARRIER_REPLENISHMENT_FAILED: DigiDollar transfer fee exceeds the wallet maximum");
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), before_rejection);
    BOOST_CHECK(broadcast_chain.submissions.empty());
    BOOST_CHECK(!wallet.IsSpent(protected_carrier.outpoint));
    wallet.m_default_max_tx_fee = wallet_limit;
    BOOST_REQUIRE_MESSAGE(RunAutomaticCarrierReplenishment(wallet, policy, 2, 1, error), error);
    ProviderMaintenanceLedger ledger;
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    const auto& partial = ledger.records.back();
    BOOST_REQUIRE(partial.state == ProviderMaintenanceState::BROADCAST);
    BOOST_REQUIRE_EQUAL(partial.outputs.size(), 1U);
    BOOST_CHECK(partial.outputs.front().purpose == PoolPurpose::ADMISSION);
    BOOST_CHECK_EQUAL(partial.outputs.front().carrier_value.value, 100);
    BOOST_CHECK_EQUAL(partial.outputs.front().dgb_value.value, 0);
    BOOST_CHECK(partial.actual_fee.value > 0 && partial.actual_fee.value <= partial.maximum_fee.value);
    BOOST_CHECK(!wallet.IsSpent(protected_carrier.outpoint));
    std::vector<ProviderPoolEntry> pool;
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    const auto admission = CountLiquiditySlots(pool, PoolPurpose::ADMISSION, PoolAsset::DD_CARRIER, 3);
    BOOST_CHECK_EQUAL(admission.ready, 1U);
    BOOST_CHECK_EQUAL(admission.pending, 1U);
    BOOST_CHECK_EQUAL(admission.missing, 1U);
    const auto operational = CountLiquiditySlots(pool, PoolPurpose::OPERATIONAL, PoolAsset::DD_CARRIER, 1);
    BOOST_CHECK_EQUAL(operational.missing, 1U);
    BOOST_CHECK(!broadcast_chain.submissions.empty());
    for (const auto& submission : broadcast_chain.submissions) {
        BOOST_CHECK(submission.relay);
        BOOST_CHECK(wallet.mapWallet.count(submission.tx->GetHash()) != 0);
        BOOST_CHECK(submission.tx->GetWitnessHash() == wallet.mapWallet.at(submission.tx->GetHash()).tx->GetWitnessHash());
    }
}

BOOST_AUTO_TEST_CASE(maintenance_reconciliation_preserves_accounting_time)
{
    using namespace paymaster_rpc::internal;
    ScopedPaymasterMockTime clock{2000};
    LOCK(m_wallet.cs_wallet);
    // A wallet that observes a confirmation at height 1 has processed that
    // block. The node is still at genesis, so no conflict proof can settle.
    m_wallet.SetLastBlockProcessed(1, uint256S("bf"));
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "maintenance time test");
    BOOST_REQUIRE(destination);
    ProviderMaintenanceRecord record;
    record.operation_id = uint256S("b1");
    record.plan_id = uint256S("b2");
    record.maximum_fee = DGBSatoshis{2000};
    // A saved policy revision can advance accounting time beyond GetTime(),
    // even without clock rollback. A lost journal reply still needs recovery.
    record.created_at = record.updated_at = 2001;
    ProviderMaintenanceOutput output;
    output.purpose = PoolPurpose::ADMISSION;
    output.script_pub_key = GetScriptForDestination(*destination);
    output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
    record.outputs = {output};
    ProviderMaintenanceLedger ledger;
    ledger.accounting_time_high_water = 2002;
    ledger.records = {record};
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    CMutableTransaction transaction;
    transaction.vin.emplace_back(COutPoint{uint256S("b3"), 0});
    transaction.vout.emplace_back(output.dgb_value.value, output.script_pub_key);
    const auto tx = MakeTransactionRef(transaction);
    auto* wtx = m_wallet.AddToWallet(tx, TxStateInactive{});
    BOOST_REQUIRE(wtx);
    size_t recovered{0};
    std::string error;
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    BOOST_CHECK_EQUAL(recovered, 1U);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::BROADCAST);
    BOOST_CHECK_EQUAL(ledger.records.front().updated_at, 2002);

    SetMockTime(1999);
    wtx->m_state = TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0};
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::CONFIRMED);
    BOOST_CHECK_EQUAL(ledger.records.front().updated_at, 2002);

    // A later observation advances the budget's high-water mark.
    wtx->m_state = TxStateInactive{};
    SetMockTime(2010);
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK_EQUAL(ledger.accounting_time_high_water, 2010);
    BOOST_CHECK_EQUAL(ledger.records.front().updated_at, 2010);
    // Older records may have a timestamp above the ledger high-water mark.
    ledger.accounting_time_high_water = 2002;
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    SetMockTime(1998);
    wtx->m_state = TxStateConflicted{uint256S("b4"), 1};
    BOOST_REQUIRE_MESSAGE(ReconcileProviderMaintenance(m_wallet, recovered, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::FAILED);
    BOOST_CHECK_EQUAL(ledger.accounting_time_high_water, 2010);
    BOOST_CHECK_EQUAL(ledger.records.front().updated_at, 2010);
    BOOST_CHECK(ledger.records.front().transaction_id == tx->GetHash());
    BOOST_CHECK_EQUAL(ledger.records.front().actual_fee.value, record.maximum_fee.value);
    BOOST_CHECK_EQUAL(m_wallet.mapWallet.size(), 1U);
}

BOOST_AUTO_TEST_CASE(obsolete_refill_release_recovers_transactions_first)
{
    ScopedPaymasterMockTime clock{2000};
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    ProviderMaintenanceLedger ledger;
    for (int index = 1; index <= 4; ++index) {
        ProviderMaintenanceRecord record;
        record.operation_id = uint256S(std::to_string(index));
        record.plan_id = uint256S(std::to_string(index + 10));
        record.kind = index == 2 ? ProviderMaintenanceKind::REPLENISH_CARRIER :
                      index == 3 ? ProviderMaintenanceKind::PREPARE_DGB : ProviderMaintenanceKind::REPLENISH_DGB;
        if (record.IsPreparation()) {
            record.preparation_authorization = uint256S("a1");
            record.preparation_request = uint256S("a2");
        }
        record.maximum_fee = DGBSatoshis{2000};
        record.created_at = record.updated_at = 1000;
        ProviderMaintenanceOutput output;
        output.purpose = PoolPurpose::ADMISSION;
        output.asset = index == 2 ? PoolAsset::DD_CARRIER : PoolAsset::DGB;
        const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "obsolete refill test");
        BOOST_REQUIRE(destination);
        output.script_pub_key = GetScriptForDestination(*destination);
        output.dgb_value = DGBSatoshis{index == 2 ? 0 : MIN_ADMISSION_DGB_SATOSHIS};
        output.carrier_value = DDCents{index == 2 ? 100 : 0};
        record.outputs = {output};
        ledger.records.push_back(record);
    }
    // Emulate commit succeeding but its reply/txid journal write being lost.
    CMutableTransaction committed;
    committed.vin.emplace_back(COutPoint{uint256S("b1"), 0});
    committed.vout.emplace_back(MIN_ADMISSION_DGB_SATOSHIS, ledger.records[3].outputs[0].script_pub_key);
    const auto tx = MakeTransactionRef(committed);
    BOOST_REQUIRE(m_wallet.AddToWallet(tx, TxStateInactive{}));
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    std::string error;
    BOOST_REQUIRE_MESSAGE(paymaster_rpc::internal::ReleaseSatisfiedProviderReplenishment(m_wallet, true, false, error), error);
    BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
    BOOST_CHECK(ledger.records[0].state == ProviderMaintenanceState::RELEASED);
    BOOST_CHECK(ledger.records[1].state == ProviderMaintenanceState::PLANNED); // Carrier targets still missing.
    BOOST_CHECK(ledger.records[2].state == ProviderMaintenanceState::PLANNED); // Explicit setup is untouched.
    BOOST_CHECK(ledger.records[3].state == ProviderMaintenanceState::BROADCAST);
    BOOST_CHECK(ledger.records[3].transaction_id == tx->GetHash());
    for (int retry = 0; retry < 2; ++retry) {
        BOOST_REQUIRE_MESSAGE(paymaster_rpc::internal::ReleaseSatisfiedProviderReplenishment(m_wallet, true, true, error), error);
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
        BOOST_CHECK(ledger.records[1].state == ProviderMaintenanceState::RELEASED);
        BOOST_CHECK(ledger.records[2].state == ProviderMaintenanceState::PLANNED);
        BOOST_CHECK(ledger.records[3].state == ProviderMaintenanceState::BROADCAST);
    }
    BOOST_CHECK_EQUAL(m_wallet.mapWallet.size(), 1U);
}

BOOST_AUTO_TEST_CASE(pool_setup_reconciles_conflict_reversal_atomically)
{
    ScopedPaymasterMockTime clock{2000};
    LOCK(m_wallet.cs_wallet);
    // A wallet that observes a confirmation at height 1 has processed that
    // block. The node is still at genesis, so no conflict proof can settle.
    m_wallet.SetLastBlockProcessed(1, uint256S("bf"));
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "setup recovery test");
    BOOST_REQUIRE(destination);
    const CScript script = GetScriptForDestination(*destination);
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256S("b1"), 0});
    funding.vout.emplace_back(MIN_ADMISSION_DGB_SATOSHIS + 1000, script);
    const auto parent = MakeTransactionRef(funding);
    BOOST_REQUIRE(m_wallet.AddToWallet(parent, TxStateInactive{}));
    CMutableTransaction setup;
    setup.vin.emplace_back(COutPoint{parent->GetHash(), 0});
    setup.vout.emplace_back(MIN_ADMISSION_DGB_SATOSHIS, script);
    const auto tx = MakeTransactionRef(setup);
    auto* wtx = m_wallet.AddToWallet(tx, TxStateInactive{});
    BOOST_REQUIRE(wtx);
    const TxStateConfirmed confirmed{Params().GenesisBlock().GetHash(), 1, 0};
    wtx->m_state = confirmed;
    ProviderMaintenanceRecord record;
    record.kind = ProviderMaintenanceKind::PREPARE_DGB;
    record.operation_id = uint256S("b2");
    record.plan_id = uint256S("b3");
    record.preparation_authorization = uint256S("b4");
    record.preparation_request = uint256S("b5");
    record.maximum_fee = DGBSatoshis{2000};
    record.created_at = record.updated_at = 1000;
    ProviderMaintenanceOutput output;
    output.asset = PoolAsset::DGB;
    output.purpose = PoolPurpose::ADMISSION;
    output.script_pub_key = script;
    output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
    record.outputs = {output};
    ProviderMaintenanceLedger ledger;
    ledger.records = {record};
    WalletBatch batch{m_wallet.GetDatabase()};
    BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
    size_t recovered{0};
    std::string error;
    BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(m_wallet, recovered, error), error);
    std::vector<ProviderPoolEntry> pool;
    BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
    BOOST_REQUIRE_EQUAL(pool.size(), 1U);
    BOOST_CHECK(pool.front().state == PoolEntryState::AVAILABLE);

    for (const TxState& failure : {TxState{TxStateConflicted{uint256S("b6"), 1}}, TxState{TxStateInactive{true}}}) {
        wtx->m_state = failure;
        BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(m_wallet, recovered, error), error);
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
        BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::FAILED);
        BOOST_CHECK(paymaster_rpc::internal::HasPendingPoolPreparation(m_wallet));
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
        BOOST_CHECK(pool.front().state == PoolEntryState::INVALIDATED);
        // Reconfirmation must update both the journal and the invalidated
        // outputs atomically; failure at commit may expose neither change.
        wtx->m_state = confirmed;
        auto& database = GetMockableDatabase(m_wallet);
        const auto before = database.m_records;
        database.m_fail_commit = true;
        BOOST_CHECK(!ReconcilePaymasterProviderMaintenance(m_wallet, recovered, error));
        database.ClearFailureInjection();
        BOOST_CHECK(database.m_records == before);
        BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(m_wallet, recovered, error), error);
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
        BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::CONFIRMED);
        BOOST_CHECK(ledger.records.front().transaction_id == tx->GetHash());
        BOOST_CHECK_EQUAL(ledger.records.front().actual_fee.value, 1000);
        BOOST_CHECK(!paymaster_rpc::internal::HasPendingPoolPreparation(m_wallet));
        BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
        BOOST_REQUIRE_EQUAL(pool.size(), 1U);
        BOOST_CHECK(pool.front().state == PoolEntryState::AVAILABLE);
        BOOST_CHECK(pool.front().reservation_id.IsNull());
    }
    BOOST_CHECK_EQUAL(m_wallet.mapWallet.size(), 2U);
    BOOST_CHECK(*wtx->tx == *tx);
}

BOOST_AUTO_TEST_CASE(recurring_maintenance_conflict_reversal_survives_restart_atomically)
{
    ScopedPaymasterMockTime clock{2000};
    for (const auto kind : {ProviderMaintenanceKind::REPLENISH_DGB,
                            ProviderMaintenanceKind::REPLENISH_CARRIER,
                            ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS}) {
        BOOST_TEST_CONTEXT("maintenance kind " << int(kind)) {
            CWallet wallet{m_node.chain.get(), "maintenance-reversal", CreateMockableWalletDatabase()};
            LOCK(wallet.cs_wallet);
            wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            wallet.SetupDescriptorScriptPubKeyMans();
            wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
            const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "maintenance recovery");
            const auto excess_destination = wallet.GetNewDestination(OutputType::BECH32M, "maintenance excess");
            BOOST_REQUIRE(destination);
            BOOST_REQUIRE(excess_destination);
            const CScript script = GetScriptForDestination(*destination);
            const CScript excess_script = GetScriptForDestination(*excess_destination);
            const bool carrier = kind != ProviderMaintenanceKind::REPLENISH_DGB;
            const bool withdrawal = kind == ProviderMaintenanceKind::WITHDRAW_CARRIER_EXCESS;
            const TxStateConfirmed confirmed{Params().GenesisBlock().GetHash(), 1, 0};
            CMutableTransaction parent;
            parent.vin.emplace_back(COutPoint{uint256S("c1"), 0});
            parent.vout.emplace_back(carrier ? 0 : MIN_ADMISSION_DGB_SATOSHIS + 1000, script);
            const auto parent_tx = MakeTransactionRef(parent);
            BOOST_REQUIRE(wallet.AddToWallet(parent_tx, confirmed));
            CMutableTransaction maintenance;
            maintenance.vin.emplace_back(COutPoint{parent_tx->GetHash(), 0});
            maintenance.vout.emplace_back(carrier ? 0 : MIN_ADMISSION_DGB_SATOSHIS, script);
            if (carrier) {
                maintenance.SetDigiDollarType(::DD_TX_TRANSFER);
                CScript metadata;
                metadata << OP_RETURN << std::vector<unsigned char>{'D', 'D'} << CScriptNum(::DD_TX_TRANSFER) << CScriptNum(100);
                if (withdrawal) {
                    maintenance.vout.emplace_back(0, excess_script);
                    metadata << CScriptNum(100);
                }
                maintenance.vout.emplace_back(0, metadata);
            }
            const auto tx = MakeTransactionRef(maintenance);
            auto* wtx = wallet.AddToWallet(tx, confirmed);
            BOOST_REQUIRE(wtx);
            ProviderMaintenanceRecord record;
            record.kind = kind;
            record.operation_id = uint256S("c2");
            record.plan_id = uint256S("c3");
            record.state = ProviderMaintenanceState::BROADCAST;
            record.transaction_id = tx->GetHash();
            record.maximum_fee = DGBSatoshis{2000};
            record.actual_fee = DGBSatoshis{1000};
            record.created_at = record.updated_at = 1000;
            ProviderMaintenanceOutput output;
            output.asset = carrier ? PoolAsset::DD_CARRIER : PoolAsset::DGB;
            output.purpose = PoolPurpose::ADMISSION;
            output.script_pub_key = script;
            output.dgb_value = DGBSatoshis{carrier ? 0 : MIN_ADMISSION_DGB_SATOSHIS};
            output.carrier_value = DDCents{carrier ? 100 : 0};
            record.outputs = {output};
            WalletBatch batch{wallet.GetDatabase()};
            if (withdrawal) {
                record.source_inputs = {COutPoint{parent_tx->GetHash(), 0}};
                record.withdrawal_excess_script_pub_key = excess_script;
                record.withdrawal_excess_amount = DDCents{100};
                ProviderPoolEntry source;
                source.outpoint = record.source_inputs.front();
                source.asset = PoolAsset::DD_CARRIER;
                source.purpose = PoolPurpose::OPERATIONAL;
                source.script_pub_key = script;
                source.carrier_value = DDCents{200};
                source.confirmation_height = 1;
                source.updated_at = 1000;
                BOOST_REQUIRE(batch.WritePaymasterProviderPool({source}));
            }
            ProviderMaintenanceLedger ledger;
            ledger.records = {record};
            BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(ledger));
            size_t recovered{0};
            std::string error;
            BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(wallet, recovered, error), error);
            std::vector<ProviderPoolEntry> pool;
            BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
            const COutPoint successor{tx->GetHash(), 0};
            const auto find_successor = [&](const auto& entries) {
                return std::find_if(entries.begin(), entries.end(), [&](const auto& entry) { return entry.outpoint == successor; });
            };
            BOOST_REQUIRE(find_successor(pool) != pool.end());
            BOOST_CHECK(find_successor(pool)->state == PoolEntryState::AVAILABLE);

            if (withdrawal) {
                pool.erase(std::remove_if(pool.begin(), pool.end(), [&](const auto& entry) {
                    return entry.outpoint == record.source_inputs.front();
                }), pool.end());
                BOOST_REQUIRE(batch.WritePaymasterProviderPool(pool));
                BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(wallet, recovered, error), error);
                BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
                BOOST_CHECK(std::none_of(pool.begin(), pool.end(), [&](const auto& entry) {
                    return entry.outpoint == record.source_inputs.front();
                }));
            }

            for (const TxState& failure : {TxState{TxStateConflicted{uint256S("c4"), 1}}, TxState{TxStateInactive{true}}}) {
                wtx->m_state = failure;
                BOOST_REQUIRE(batch.WriteTx(*wtx));
                BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(wallet, recovered, error), error);
                BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(ledger));
                BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::FAILED);
                BOOST_REQUIRE(batch.ReadPaymasterProviderPool(pool));
                BOOST_REQUIRE(find_successor(pool) != pool.end());
                BOOST_CHECK(find_successor(pool)->state == PoolEntryState::INVALIDATED);
                if (withdrawal) {
                    const auto source = std::find_if(pool.begin(), pool.end(), [&](const auto& entry) {
                        return entry.outpoint == record.source_inputs.front();
                    });
                    BOOST_REQUIRE(source != pool.end());
                    BOOST_CHECK(source->state == PoolEntryState::COMMITTED);
                    BOOST_CHECK(source->reservation_id == record.operation_id);
                    // Models a pre-fix wallet whose source was incorrectly
                    // released. Admission must still honor the signed journal.
                    auto stale_pool = pool;
                    auto stale_source = std::find_if(stale_pool.begin(), stale_pool.end(), [&](const auto& entry) {
                        return entry.outpoint == record.source_inputs.front();
                    });
                    stale_source->state = PoolEntryState::AVAILABLE;
                    stale_source->reservation_id.SetNull();
                    ProviderPoolEntry free_dgb;
                    free_dgb.outpoint = COutPoint{uint256S("cf"), 0};
                    free_dgb.asset = PoolAsset::DGB;
                    free_dgb.purpose = PoolPurpose::OPERATIONAL;
                    free_dgb.script_pub_key = script;
                    free_dgb.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
                    free_dgb.confirmation_height = 1;
                    free_dgb.updated_at = 1000;
                    stale_pool.push_back(free_dgb);
                    ProviderPolicy paid;
                    paid.funding_models = FUNDING_MODEL_USER_PAID;
                    paid.fee_rate_bps = 50;
                    paid.maximum_network_fee = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
                    BOOST_CHECK_EQUAL(GetPaymasterProviderPoolReadiness(wallet, stale_pool, paid, 100, 1).complete_operational_slots, 0U);
                }
                ProviderMaintenanceBudgetUsage usage;
                BOOST_REQUIRE(SummarizeProviderMaintenanceBudget(ledger, 2000, usage, error));
                BOOST_CHECK_EQUAL(usage.reserved_fee.value, 1000);

                CWallet restarted{m_node.chain.get(), "maintenance-reversal-restart", DuplicateMockDatabase(wallet.GetDatabase())};
                BOOST_REQUIRE(restarted.LoadWallet() == DBErrors::LOAD_OK);
                LOCK(restarted.cs_wallet);
                restarted.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
                auto& saved = restarted.mapWallet.at(tx->GetHash());
                WalletBatch restarted_batch{restarted.GetDatabase()};
                saved.m_state = TxStateInMempool{};
                BOOST_REQUIRE(restarted_batch.WriteTx(saved));
                BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(restarted, recovered, error), error);
                BOOST_REQUIRE(restarted_batch.ReadPaymasterMaintenanceLedger(ledger));
                BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::BROADCAST);
                BOOST_REQUIRE(restarted_batch.ReadPaymasterProviderPool(pool));
                BOOST_REQUIRE(find_successor(pool) != pool.end());
                BOOST_CHECK(find_successor(pool)->state == PoolEntryState::PENDING_SUCCESSOR);
                BOOST_CHECK(find_successor(pool)->reservation_id == record.operation_id);
                BOOST_REQUIRE(SummarizeProviderMaintenanceBudget(ledger, 2000, usage, error));
                BOOST_CHECK_EQUAL(usage.reserved_fee.value, 1000);

                saved.m_state = confirmed;
                BOOST_REQUIRE(restarted_batch.WriteTx(saved));
                auto& database = GetMockableDatabase(restarted);
                const auto before = database.m_records;
                database.m_fail_commit = true;
                BOOST_CHECK(!ReconcilePaymasterProviderMaintenance(restarted, recovered, error));
                database.ClearFailureInjection();
                BOOST_CHECK(database.m_records == before);
                BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(restarted, recovered, error), error);
                BOOST_REQUIRE(restarted_batch.ReadPaymasterMaintenanceLedger(ledger));
                BOOST_CHECK(ledger.records.front().state == ProviderMaintenanceState::CONFIRMED);
                BOOST_CHECK(ledger.records.front().transaction_id == tx->GetHash());
                BOOST_REQUIRE(restarted_batch.ReadPaymasterProviderPool(pool));
                BOOST_REQUIRE(find_successor(pool) != pool.end());
                BOOST_CHECK(find_successor(pool)->state == PoolEntryState::AVAILABLE);
                BOOST_CHECK(find_successor(pool)->reservation_id.IsNull());
                BOOST_REQUIRE(SummarizeProviderMaintenanceBudget(ledger, 2000, usage, error));
                BOOST_CHECK_EQUAL(usage.reserved_fee.value, 0);
                BOOST_CHECK_EQUAL(usage.spent_last_day.value, 1000);
                const auto reconciled = database.m_records;
                BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderMaintenance(restarted, recovered, error), error);
                BOOST_CHECK(database.m_records == reconciled);
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(retirement_finance_recovers_wallet_commit_after_write_failure_and_restart)
{
    ScopedPaymasterMockTime clock{2000};
    LOCK(m_wallet.cs_wallet);
    m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    m_wallet.SetupDescriptorScriptPubKeyMans();
    m_wallet.SetBroadcastTransactions(false);
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "retirement test", 1000, identity, error));
    const auto destination = m_wallet.GetNewDestination(OutputType::BECH32M, "retirement test");
    BOOST_REQUIRE(destination);
    const CScript script = GetScriptForDestination(*destination);
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256S("c1"), 0});
    funding.vout.emplace_back(100000, script);
    const auto parent = MakeTransactionRef(funding);
    BOOST_REQUIRE(m_wallet.AddToWallet(parent, TxStateInactive{}));
    CMutableTransaction retirement;
    retirement.vin.emplace_back(COutPoint{parent->GetHash(), 0});
    retirement.vout.emplace_back(98000, script);
    const auto tx = MakeTransactionRef(retirement);
    BOOST_REQUIRE(m_wallet.CommitTransaction(tx,
        {{paymaster_rpc::internal::PAYMASTER_RETIREMENT_PROVIDER_KEY, identity.provider_id.GetHex()}}, {}, &error));
    auto& database = GetMockableDatabase(m_wallet);
    // Model the real post-commit gap: the wallet has signed bytes but the
    // subsequent finance write fails. Reopening must discover its own marker.
    const auto before = database.m_records;
    database.FailWriteAt(0);
    size_t changed{0};
    BOOST_CHECK(!ReconcilePaymasterProviderFinances(m_wallet, changed, error));
    database.ClearFailureInjection();
    BOOST_CHECK(database.m_records == before);
    CWallet reopened{m_node.chain.get(), "retirement-restart", DuplicateMockDatabase(database)};
    BOOST_REQUIRE(reopened.LoadWallet() == DBErrors::LOAD_OK);
    BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderFinances(reopened, changed, error), error);
    WalletBatch batch{reopened.GetDatabase()};
    ProviderFinanceLedger finance;
    BOOST_REQUIRE(batch.ReadPaymasterFinanceLedger(finance));
    BOOST_REQUIRE_EQUAL(finance.events.size(), 1U);
    BOOST_CHECK(finance.events.front().kind == ProviderFinanceEventKind::POOL_RETIREMENT);
    BOOST_CHECK(finance.events.front().transaction_id == tx->GetHash());
    BOOST_CHECK_EQUAL(finance.events.front().dgb_cost.value, 2000);
    BOOST_REQUIRE_MESSAGE(ReconcilePaymasterProviderFinances(reopened, changed, error), error);
    BOOST_CHECK_EQUAL(changed, 0U);
    BOOST_REQUIRE(batch.ReadPaymasterFinanceLedger(finance));
    BOOST_CHECK_EQUAL(finance.events.size(), 1U);
    BOOST_CHECK_EQUAL(reopened.mapWallet.size(), 2U);
}

BOOST_AUTO_TEST_CASE(operator_readiness_and_legacy_backup_do_not_write)
{
    // WalletTestingSetup loads the mock DB without attaching/scanning the wallet.
    // Model the processed chain tip required by a loaded wallet's status RPC.
    const auto height = m_node.chain->getHeight();
    BOOST_REQUIRE(height.has_value());
    const uint256 tip = m_node.chain->getBlockHash(*height);
    std::string error;
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.SetLastBlockProcessed(*height, tip);
        m_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        m_wallet.SetupDescriptorScriptPubKeyMans();
        ProviderIdentityRecord identity;
        BOOST_REQUIRE(CreatePaymasterIdentity(m_wallet, "Read-only operator", 1000, identity, error));
        BOOST_REQUIRE(m_wallet.GetDatabase().MakeBatch()->Erase(DBKeys::PAYMASTER_BACKUP_STATUS));
        ProviderPoolEntry entry;
        entry.outpoint = COutPoint{uint256S("abcd"), 0};
        entry.purpose = PoolPurpose::ADMISSION;
        entry.asset = PoolAsset::DGB;
        entry.script_pub_key = identity.identity_script;
        entry.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        entry.confirmation_height = 1;
        entry.updated_at = 1000;
        BOOST_REQUIRE(WalletBatch{m_wallet.GetDatabase()}.WritePaymasterProviderPool({entry}));
    }
    const auto before = GetMockableDatabase(m_wallet).m_records;
    const auto updates = m_wallet.GetDatabase().nUpdateCounter.load();
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    const auto readiness = paymaster_rpc::internal::GetProviderReadiness(m_wallet, context, false, false);
    BOOST_REQUIRE_EQUAL(readiness.pool_entries.size(), 1U);
    BOOST_CHECK_EQUAL(readiness.pool_entries[0].confirmation_height, 0);
    ProviderBackupStatus backup;
    BOOST_REQUIRE(GetPaymasterProviderBackupStatus(m_wallet, backup, 2000, error, false));
    BOOST_CHECK(ProviderBackupRequired(backup));
    BOOST_CHECK(!WalletBatch{m_wallet.GetDatabase()}.HasPaymasterBackupStatus());
    BOOST_CHECK_EQUAL(m_wallet.GetDatabase().nUpdateCounter.load(), updates);
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
}

BOOST_AUTO_TEST_CASE(automatic_submit_defers_before_wallet_or_index_wait)
{
    SyncWithValidationInterfaceQueue();
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    {
        LOCK(context.wallets_mutex);
        context.wallets.emplace_back(&m_wallet, [](CWallet*) {});
    }
    {
        LOCK(m_wallet.cs_wallet);
        // Model a new block arriving after the outer submit handler checked
        // readiness. The native finalization service must defer before validating or signing.
        m_wallet.SetLastBlockProcessed(0, uint256::ONE);
    }
    const auto before = GetMockableDatabase(m_wallet).m_records;
    BOOST_CHECK_EXCEPTION(
        paymaster_app::SubmitPaymasterTransaction(context, m_wallet, PartiallySignedTransaction{}, paymaster_app::ExecutionMode::AUTOMATIC),
        ApplicationError, [](const ApplicationError& error) {
            return error.kind == ErrorKind::WALLET && error.code == "PAYMASTER_PROVIDER_SYNCING";
        });
    BOOST_CHECK(GetMockableDatabase(m_wallet).m_records == before);
}

BOOST_AUTO_TEST_CASE(stale_submit_is_consumed_without_faulting_provider)
{
    SyncWithValidationInterfaceQueue();
    CWallet provider_wallet{m_node.chain.get(), "stale-provider", CreateMockableWalletDatabase()};
    BOOST_REQUIRE(provider_wallet.LoadWallet() == DBErrors::LOAD_OK);
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    Manager manager{true};
    context.paymaster = &manager;
    context.wallets.emplace_back(&provider_wallet, [](CWallet*) {});
    ProviderIdentityRecord identity;
    std::string error;
    {
        LOCK(provider_wallet.cs_wallet);
        provider_wallet.SetLastBlockProcessed(*m_node.chain->getHeight(),
                                      m_node.chain->getBlockHash(*m_node.chain->getHeight()));
        provider_wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        provider_wallet.SetupDescriptorScriptPubKeyMans();
        BOOST_REQUIRE(CreatePaymasterIdentity(provider_wallet, "Stale submit", GetTime(), identity, error));
        ProviderSettings settings;
        settings.enabled = true;
        settings.policy_hash = uint256::ONE;
        settings.updated_at = GetTime();
        settings.operation_mode = ProviderOperationMode::MANUAL;
        BOOST_REQUIRE(WalletBatch{provider_wallet.GetDatabase()}.WritePaymasterSettings(settings));
    }
    BOOST_REQUIRE(context.paymaster->StartProvider(provider_wallet.GetName(), identity.provider_id));
    PaymasterSubmit submit;
    submit.genesis_hash = Params().GenesisBlock().GetHash();
    submit.provider_id = identity.provider_id;
    submit.request_id = "550e8400-e29b-41d4-a716-446655440088";
    submit.session_id = uint256S("81");
    submit.quote_id = uint256S("82");
    submit.commit_key = uint256S("83");
    submit.template_commitment = uint256S("84");
    submit.user_psbt = {1};
    BOOST_REQUIRE(ValidateSubmitEnvelope(submit, submit.genesis_hash, error));
    BOOST_REQUIRE(context.paymaster->EnqueueDirectMessage(31, uint256S("85"), 100,
        DirectPayload{submit}, GetTime()));
    PaymasterSubmit other = submit;
    other.provider_id = uint256S("86");
    BOOST_REQUIRE(context.paymaster->EnqueueDirectMessage(32, uint256S("87"), 100,
        DirectPayload{other}, GetTime()));
    JSONRPCRequest request;
    request.context = &context;
    request.strMethod = "processpaymastersubmits";
    request.params = UniValue{UniValue::VARR};
    const auto before = GetMockableDatabase(provider_wallet).m_records;
    UniValue result;
    try {
        result = processpaymastersubmits().HandleRequest(request);
    } catch (const UniValue& rpc_error) {
        BOOST_FAIL(rpc_error.write());
    }
    BOOST_CHECK(result.find_value("processed").isTrue());
    BOOST_CHECK(result.find_value("rejected").isTrue());
    BOOST_CHECK_EQUAL(result.find_value("rejection_reason").get_str(), "PAYMASTER_SUBMIT_BINDING_MISMATCH");
    BOOST_CHECK_EQUAL(context.paymaster->DirectMessageCount(), 1U);
    BOOST_CHECK(!processpaymastersubmits().HandleRequest(request).find_value("processed").get_bool());
    BOOST_CHECK(context.paymaster->IsProviderRunning(provider_wallet.GetName(), identity.provider_id));
    BOOST_CHECK(GetMockableDatabase(provider_wallet).m_records == before);
}

BOOST_AUTO_TEST_CASE(unknown_recovery_submit_is_consumed_before_normal_work)
{
    BOOST_REQUIRE(!g_txindex);
    struct IndexCleanup {
        ~IndexCleanup()
        {
            if (g_txindex) g_txindex->Interrupt();
            SyncWithValidationInterfaceQueue();
            if (g_txindex) g_txindex->Stop();
            g_txindex.reset();
        }
    } index_cleanup;
    g_txindex = std::make_unique<TxIndex>(interfaces::MakeChain(m_node), 1 << 20, true);
    BOOST_REQUIRE(g_txindex->Init());
    BOOST_REQUIRE(g_txindex->StartBackgroundSync());
    IndexWaitSynced(*g_txindex);

    for (const bool automatic : {false, true}) {
        CWallet wallet{m_node.chain.get(), "recovery-queue", CreateMockableWalletDatabase()};
        BOOST_REQUIRE(wallet.LoadWallet() == DBErrors::LOAD_OK);
        WalletContext context;
        context.chain = m_node.chain.get();
        context.args = m_node.args;
        Manager manager{true};
        context.paymaster = &manager;
        context.wallets.emplace_back(&wallet, [](CWallet*) {});
        ProviderIdentityRecord identity;
        std::string error;
        {
            LOCK(wallet.cs_wallet);
            wallet.SetLastBlockProcessed(*m_node.chain->getHeight(),
                                        m_node.chain->getBlockHash(*m_node.chain->getHeight()));
            wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            wallet.SetupDescriptorScriptPubKeyMans();
            BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Recovery queue", GetTime(), identity, error));
            ProviderSettings settings;
            settings.enabled = true;
            settings.policy_hash = uint256::ONE;
            settings.updated_at = GetTime();
            settings.operation_mode = automatic ? ProviderOperationMode::AUTOMATIC : ProviderOperationMode::MANUAL;
            BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.WritePaymasterSettings(settings));
        }
        BOOST_REQUIRE(manager.StartProvider(wallet.GetName(), identity.provider_id));
        manager.SetProviderServiceStatus(wallet.GetName(), ProviderServiceState::ACTIVE);
        AlternativeRecoverySubmit recovery;
        recovery.genesis_hash = Params().GenesisBlock().GetHash();
        recovery.recovery_provider_id = identity.provider_id;
        recovery.request_id = "550e8400-e29b-41d4-a716-446655440089";
        recovery.session_id = uint256S("91");
        recovery.recovery_id = uint256S("92");
        recovery.recovery_request_hash = uint256S("93");
        recovery.recovery_commit_key = uint256S("94");
        recovery.template_commitment = uint256S("95");
        recovery.user_psbt = {1};
        BOOST_REQUIRE(ValidateAlternativeRecoverySubmitEnvelope(recovery, recovery.genesis_hash, error));
        BOOST_REQUIRE(manager.EnqueueDirectMessage(31, uint256S("96"), 100, DirectPayload{recovery}, GetTime()));
        PaymasterSubmit normal;
        normal.genesis_hash = recovery.genesis_hash;
        normal.provider_id = identity.provider_id;
        normal.request_id = "550e8400-e29b-41d4-a716-446655440088";
        normal.session_id = uint256S("81");
        normal.quote_id = uint256S("82");
        normal.commit_key = uint256S("83");
        normal.template_commitment = uint256S("84");
        normal.user_psbt = {1};
        BOOST_REQUIRE(manager.EnqueueDirectMessage(32, uint256S("85"), 100, DirectPayload{normal}, GetTime()));
        const auto before = GetMockableDatabase(wallet).m_records;
        // A stale scheduler tick must leave both queued submissions for
        // the manual operator. The opposite mismatch must also preserve them.
        const auto stale_mode = automatic ? paymaster_app::ExecutionMode::MANUAL : paymaster_app::ExecutionMode::AUTOMATIC;
        const auto wrong_mode = [&](const ApplicationError& failure) {
            return failure.code == (automatic ? "PAYMASTER_AUTOMATIC_SERVICE_ACTIVE" : "PAYMASTER_MANUAL_PROCESSING");
        };
        BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterSubmits(context, wallet, stale_mode), ApplicationError, wrong_mode);
        BOOST_CHECK_EXCEPTION(paymaster_app::ProcessPaymasterRequests(context, wallet, stale_mode), ApplicationError, wrong_mode);
        BOOST_CHECK(GetMockableDatabase(wallet).m_records == before);
        for (const auto* expected_type : {"recovery_submit", "submit"}) {
            if (automatic) {
                paymaster_app::ProviderProcessingResult result;
                BOOST_REQUIRE(RunPaymasterBackgroundWork(context, wallet, [&] {
                    result = paymaster_app::ProcessPaymasterSubmits(context, wallet, paymaster_app::ExecutionMode::AUTOMATIC);
                }));
                BOOST_CHECK(result.HasMessage());
                BOOST_CHECK(!result.queued.value_or(false));
                BOOST_CHECK(result.IsRejected());
                if (std::string(expected_type) == "recovery_submit") {
                    BOOST_CHECK_EQUAL(result.message_type.value_or(""), expected_type);
                }
                BOOST_CHECK_EQUAL(result.rejection_reason.value_or(""),
                    std::string(expected_type) == "submit" ? "PAYMASTER_SUBMIT_BINDING_MISMATCH" : "PAYMASTER_RECOVERY_SUBMIT_BINDING_MISMATCH");
            } else {
                JSONRPCRequest request;
                request.context = &context;
                request.strMethod = "processpaymastersubmits";
                request.params = UniValue{UniValue::VARR};
                UniValue result;
                try {
                    result = processpaymastersubmits().HandleRequest(request);
                } catch (const UniValue& rpc_error) {
                    BOOST_FAIL(rpc_error.write());
                }
                BOOST_CHECK(result.find_value("processed").isTrue());
                BOOST_CHECK(result.find_value("rejected").isTrue());
                BOOST_CHECK(result.find_value("queued").isFalse());
                if (std::string(expected_type) == "recovery_submit") {
                    BOOST_CHECK_EQUAL(result.find_value("message_type").get_str(), expected_type);
                }
                BOOST_CHECK_EQUAL(result.find_value("rejection_reason").get_str(),
                    std::string(expected_type) == "submit" ? "PAYMASTER_SUBMIT_BINDING_MISMATCH" : "PAYMASTER_RECOVERY_SUBMIT_BINDING_MISMATCH");
            }
            BOOST_CHECK(GetMockableDatabase(wallet).m_records == before);
            BOOST_CHECK(manager.IsProviderRunning(wallet.GetName(), identity.provider_id));
            BOOST_CHECK(manager.GetProviderServiceStatus(wallet.GetName()).state != ProviderServiceState::FAULT);
            BOOST_CHECK_EQUAL(manager.DirectMessageCount(), std::string(expected_type) == "submit" ? 0U : 1U);
        }
    }
}

BOOST_AUTO_TEST_CASE(carrier_withdrawal_respects_new_manual_source_lock)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet wallet{m_node.chain.get(), "review-carrier-lock", CreateMockableWalletDatabase()};
    {
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
        wallet.SetBroadcastTransactions(false);
        wallet.EnsureDDWallet();
    }
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Review manual locks", 1000, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_USER_PAID;
    policy.fee_rate_bps = 50;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{1000000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 1001, error));
    ProviderLiquidityPolicy liquidity;
    liquidity.target_admission_carriers = 3;
    liquidity.target_operational_carriers = 1;
    liquidity.paid_maintenance_approved = true;
    liquidity.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
    liquidity.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
    liquidity.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
    liquidity.updated_at = 1002;
    BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(wallet, liquidity, 1002, error));
    CMutableTransaction funding;
    funding.SetDigiDollarType(::DD_TX_TRANSFER);
    funding.vin.emplace_back(COutPoint{uint256S("f1"), 0});
    funding.vout.emplace_back(COIN, identity.identity_script);
    funding.vout.emplace_back(0, identity.identity_script);
    funding.vout.emplace_back(0, CScript{} << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
        << CScriptNum(::DD_TX_TRANSFER) << CScriptNum(200));
    ProviderPoolEntry carrier;
    carrier.outpoint = COutPoint{funding.GetHash(), 1};
    carrier.purpose = PoolPurpose::OPERATIONAL;
    carrier.asset = PoolAsset::DD_CARRIER;
    carrier.script_pub_key = identity.identity_script;
    carrier.carrier_value = DDCents{200};
    carrier.confirmation_height = 1;
    carrier.updated_at = 1003;
    {
        LOCK(wallet.cs_wallet);
        BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
            TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
        wallet.GetDDWallet()->AddDDUTXO(carrier.outpoint, 200);
        BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.WriteDDUTXO(carrier.outpoint, 200));
    }
    BOOST_REQUIRE(SetPaymasterProviderPoolEntries(wallet, {carrier}, error));
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    Manager manager{true};
    context.paymaster = &manager;
    paymaster_app::CarrierWithdrawalParameters request;
    const auto preview = paymaster_app::WithdrawPaymasterCarrier(context, wallet, request);
    BOOST_REQUIRE(preview.plan_id);
    {
        LOCK(wallet.cs_wallet);
        wallet.LockCoin(carrier.outpoint);
        BOOST_REQUIRE(wallet.IsOrdinaryLockedCoin(carrier.outpoint));
    }
    request.execute = true;
    request.plan_id = preview.plan_id;
    const auto before = GetMockableDatabase(wallet).m_records;
    BOOST_CHECK_EXCEPTION(paymaster_app::WithdrawPaymasterCarrier(context, wallet, request), ApplicationError,
        [](const ApplicationError& failure) {
            return std::string{failure.what()}.find("PAYMASTER_PROVIDER_INPUT_LOCKED") != std::string::npos;
        });
    BOOST_CHECK(GetMockableDatabase(wallet).m_records == before);
    {
        LOCK(wallet.cs_wallet);
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
        BOOST_CHECK(wallet.IsOrdinaryLockedCoin(carrier.outpoint));
        BOOST_CHECK(!wallet.IsSpent(carrier.outpoint));
        BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
        wallet.UnlockCoin(carrier.outpoint);
    }
    // Removing the operator's veto permits exactly the previously reviewed
    // operation; the ordinary signer and financial accounting remain live.
    const auto executed = paymaster_app::WithdrawPaymasterCarrier(context, wallet, request);
    BOOST_CHECK(executed.executed.value_or(false));
}
BOOST_AUTO_TEST_CASE(dgb_rebalance_respects_new_manual_source_lock)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet wallet{m_node.chain.get(), "review-dgb-lock", CreateMockableWalletDatabase()};
    ProviderIdentityRecord identity;
    std::string error;
    {
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
        wallet.SetBroadcastTransactions(false);
    }
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Review DGB lock", 1000, identity, error));
    ProviderPolicy policy;
    policy.funding_models = FUNDING_MODEL_SPONSORED;
    policy.fee_rate_bps = 0;
    policy.min_payment = DDCents{100};
    policy.max_payment = DDCents{1000000};
    policy.maximum_network_fee = DGBSatoshis{20000000};
    BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 1001, error));
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256S("f2"), 0});
    std::vector<ProviderPoolEntry> pool;
    for (uint32_t index{0}; index < 5; ++index) {
        funding.vout.emplace_back(COIN, identity.identity_script);
        ProviderPoolEntry entry;
        entry.outpoint.n = index;
        entry.purpose = index < 4 ? PoolPurpose::ADMISSION : PoolPurpose::OPERATIONAL;
        entry.asset = PoolAsset::DGB;
        entry.script_pub_key = identity.identity_script;
        entry.dgb_value = DGBSatoshis{COIN};
        entry.confirmation_height = 1;
        entry.updated_at = 1002;
        pool.push_back(entry);
    }
    const COutPoint selected{funding.GetHash(), 3};
    {
        LOCK(wallet.cs_wallet);
        BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
            TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
        for (auto& entry : pool) entry.outpoint.hash = funding.GetHash();
    }
    BOOST_REQUIRE(SetPaymasterProviderPoolEntries(wallet, pool, error));
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    Manager manager{true};
    context.paymaster = &manager;
    paymaster_app::PoolRebalanceParameters request;
    request.admission = 3;
    request.operational = 1;
    request.admission_carriers = 0;
    request.operational_carriers = 0;
    request.dgb_only = true;
    request.maximum_fee = 20000000;
    const auto preview = paymaster_app::RebalancePaymasterPool(context, wallet, request);
    BOOST_REQUIRE(preview.plan_id);
    {
        LOCK(wallet.cs_wallet);
        wallet.LockCoin(selected);
        BOOST_REQUIRE(wallet.IsOrdinaryLockedCoin(selected));
    }
    request.execute = true;
    request.plan_id = preview.plan_id;
    const auto before = GetMockableDatabase(wallet).m_records;
    BOOST_CHECK_EXCEPTION(paymaster_app::RebalancePaymasterPool(context, wallet, request), ApplicationError,
        [](const ApplicationError& failure) {
            return std::string{failure.what()}.find("PAYMASTER_PROVIDER_INPUT_LOCKED") != std::string::npos;
        });
    BOOST_CHECK(GetMockableDatabase(wallet).m_records == before);
    {
        LOCK(wallet.cs_wallet);
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
        BOOST_CHECK(wallet.IsOrdinaryLockedCoin(selected));
        BOOST_CHECK(!wallet.IsSpent(selected));
        BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
        wallet.UnlockCoin(selected);
    }
    // Removing the operator's veto permits exactly the previously reviewed
    // operation; the ordinary signer and financial accounting remain live.
    const auto executed = paymaster_app::RebalancePaymasterPool(context, wallet, request);
    BOOST_CHECK(executed.executed.value_or(false));
}

BOOST_AUTO_TEST_CASE(retirement_execution_rechecks_saved_configuration_without_transport_guard)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    CWallet wallet{m_node.chain.get(), "retirement-configuration", CreateMockableWalletDatabase()};
    LOCK(wallet.cs_wallet);
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
    wallet.SetupDescriptorScriptPubKeyMans();
    wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
    wallet.SetBroadcastTransactions(false);
    ProviderIdentityRecord identity;
    std::string error;
    BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Retirement configuration", 1000, identity, error));
    ProviderLiquidityPolicy liquidity;
    liquidity.updated_at = 1000;
    liquidity.paid_maintenance_approved = true;
    liquidity.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
    liquidity.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
    liquidity.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
    ApproveRefillExecution(wallet, liquidity, FundingModel::SPONSORED);
    ProviderPolicy offer;
    BOOST_REQUIRE(GetPaymasterProviderPolicy(wallet, offer));
    CMutableTransaction funding;
    funding.vin.emplace_back(COutPoint{uint256S("f3"), 0});
    funding.vout.emplace_back(COIN, identity.identity_script);
    funding.vout.emplace_back(COIN, identity.identity_script);
    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
        TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
    ProviderPoolEntry source;
    source.outpoint = COutPoint{funding.GetHash(), 0};
    source.purpose = PoolPurpose::ADMISSION;
    source.dgb_value = DGBSatoshis{COIN};
    source.script_pub_key = identity.identity_script;
    source.confirmation_height = 1;
    source.updated_at = 1000;
    auto retained = source;
    retained.outpoint.n = 1;
    BOOST_REQUIRE(SetPaymasterProviderPoolEntries(wallet, {source, retained}, error));
    paymaster_app::PoolRetirementMaintenanceAuthority authority;
    authority.provider_id = identity.provider_id;
    authority.reviewed_plan = uint256::ONE;
    authority.provider_policy_hash = GetProviderPolicyHash(offer);
    authority.liquidity_revision = liquidity.updated_at;
    authority.sources = {source};
    authority.retained_ready.emplace(retained.outpoint, ProviderMaintenanceOutput{
        retained.purpose, retained.asset, retained.script_pub_key, retained.dgb_value, retained.carrier_value});
    authority.maximum_fee = DGBSatoshis{20000000};
    paymaster_app::DGBMaintenanceTransfer transfer;
    CTxDestination destination;
    BOOST_REQUIRE(ExtractDestination(identity.identity_script, destination));
    transfer.recipients.push_back({destination, COIN, true});
    transfer.coin_control.m_allow_other_inputs = false;
    transfer.coin_control.m_allow_paymaster_pool_inputs = true;
    transfer.coin_control.Select(source.outpoint);
    std::vector<paymaster_app::ProviderMaintenanceTransaction> transactions;
    auto changed_offer = offer;
    ++changed_offer.max_payment.value;
    BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, changed_offer, 1001, error));
    const auto changed_policy = GetMockableDatabase(wallet).m_records;
    BOOST_CHECK(!paymaster_app::ExecuteProviderMaintenanceTransactions(wallet, authority, {transfer}, transactions, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_PROVIDER_POLICY_CHANGED");
    BOOST_CHECK(transactions.empty());
    BOOST_CHECK(GetMockableDatabase(wallet).m_records == changed_policy);
    BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, offer, 1002, error));
    ++liquidity.updated_at;
    BOOST_REQUIRE(SetPaymasterProviderLiquidityPolicy(wallet, liquidity, liquidity.updated_at, error));
    const auto changed_liquidity = GetMockableDatabase(wallet).m_records;
    BOOST_CHECK(!paymaster_app::ExecuteProviderMaintenanceTransactions(wallet, authority, {transfer}, transactions, error));
    BOOST_CHECK_EQUAL(error, "PAYMASTER_LIQUIDITY_POLICY_CHANGED");
    BOOST_CHECK(transactions.empty());
    BOOST_CHECK(GetMockableDatabase(wallet).m_records == changed_liquidity);
    // Both the reviewed source and the current policy still match. A new
    // veto on the retained coin must nevertheless prevent signing.
    authority.liquidity_revision = liquidity.updated_at;
    for (const auto& veto : {retained.outpoint, source.outpoint}) {
        BOOST_REQUIRE(wallet.LockCoin(veto));
        const auto locked = GetMockableDatabase(wallet).m_records;
        BOOST_CHECK(!paymaster_app::ExecuteProviderMaintenanceTransactions(wallet, authority, {transfer}, transactions, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_POOL_PLAN_CHANGED");
        BOOST_CHECK(transactions.empty());
        BOOST_CHECK(GetMockableDatabase(wallet).m_records == locked);
        BOOST_CHECK(!wallet.IsSpent(source.outpoint));
        wallet.UnlockCoin(veto);
    }
    // The internal pool flag bypasses only pool protection: an input that an
    // input reservation binds stays rejected by coin selection.
    const std::string reserved_error{"reserved by an active Paymaster session"};
    TransactionCreationError creation_error;
    const auto over_cap = CreateTransaction(wallet, transfer.recipients, -1, transfer.coin_control,
                                            /*sign=*/true, creation_error, /*maximum_fee=*/1);
    BOOST_CHECK(!over_cap);
    BOOST_CHECK(creation_error == TransactionCreationError::FEE_LIMIT);
    const auto pool_spend = CreateTransaction(wallet, transfer.recipients, -1, transfer.coin_control, true);
    BOOST_CHECK(pool_spend || util::ErrorString(pool_spend).original.find(reserved_error) == std::string::npos);
    InputReservation bound;
    bound.outpoint = source.outpoint;
    bound.request_id = "550e8400-e29b-41d4-a716-446655449402";
    bound.session_id = GetRandHash();
    BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.WritePaymasterReservation(bound));
    const auto bound_spend = CreateTransaction(wallet, transfer.recipients, -1, transfer.coin_control, true);
    BOOST_REQUIRE(!bound_spend);
    BOOST_CHECK(util::ErrorString(bound_spend).original.find(reserved_error) != std::string::npos);
    BOOST_REQUIRE(WalletBatch{wallet.GetDatabase()}.ErasePaymasterReservation(source.outpoint));
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
    BOOST_CHECK(!wallet.IsSpent(source.outpoint));
    BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
}

BOOST_AUTO_TEST_CASE(accepted_legacy_finite_setup_executes_across_journal_migration)
{
    ScopedPaymasterMockTime clock{2000};
    SyncWithValidationInterfaceQueue();
    for (const bool migrate_first : {false, true}) {
        PaymasterBroadcastChain broadcast_chain{*m_node.chain};
        CWallet wallet{&broadcast_chain, migrate_first ? "setup-v1-migrated" : "setup-v1", CreateMockableWalletDatabase()};
        LOCK(wallet.cs_wallet);
        wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
        wallet.SetupDescriptorScriptPubKeyMans();
        wallet.SetLastBlockProcessed(100, Params().GenesisBlock().GetHash());
        wallet.SetBroadcastTransactions(true);
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Accepted V1 setup", 1000, identity, error));
        ProviderLiquidityPolicy policy;
        policy.updated_at = 1000;
        policy.maximum_maintenance_fee_per_transaction = DGBSatoshis{20000000};
        policy.maximum_maintenance_fee_per_hour = DGBSatoshis{40000000};
        policy.maximum_maintenance_fee_per_day = DGBSatoshis{60000000};
        ApproveRefillExecution(wallet, policy, FundingModel::SPONSORED);
        BOOST_CHECK(!policy.paid_maintenance_approved);
        CMutableTransaction funding;
        funding.vin.emplace_back(COutPoint{uint256S("f4"), 0});
        funding.vout.emplace_back(COIN, identity.identity_script);
        BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(funding),
            TxStateConfirmed{Params().GenesisBlock().GetHash(), 1, 0}));
        const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "Retained V1 reserve");
        BOOST_REQUIRE(destination);
        ProviderMaintenanceRecord operation;
        operation.operation_id = uint256S("f401");
        operation.plan_id = uint256S("f402");
        operation.kind = ProviderMaintenanceKind::PREPARE_DGB;
        operation.maximum_fee = DGBSatoshis{20000000};
        operation.preparation_authorization = paymaster_app::PoolPreparationAuthorization(wallet);
        operation.preparation_request = uint256S("f403");
        operation.created_at = operation.updated_at = 1000;
        ProviderMaintenanceOutput output;
        output.purpose = PoolPurpose::ADMISSION;
        output.script_pub_key = GetScriptForDestination(*destination);
        output.dgb_value = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        operation.outputs = {output};
        ProviderMaintenanceLedger legacy;
        legacy.version = 1;
        legacy.accounting_time_high_water = 1000;
        legacy.records = {operation};
        auto& database = GetMockableDatabase(wallet);
        BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_MAINTENANCE_LEDGER, legacy));
        BOOST_REQUIRE(database.MakeBatch()->Erase(DBKeys::PAYMASTER_SETUP_AUTHORIZATION));
        WalletBatch batch{database};
        ProviderMaintenanceLedger saved;
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedgerWithStatus(saved) == DatabaseReadStatus::FOUND);
        BOOST_CHECK_EQUAL(saved.version, 1U);
        if (migrate_first) {
            BOOST_REQUIRE(batch.WritePaymasterMaintenanceLedger(legacy));
            ProviderSetupAuthorization fence;
            BOOST_REQUIRE(batch.ReadPaymasterSetupAuthorizationWithStatus(fence) == DatabaseReadStatus::FOUND);
            BOOST_CHECK_EQUAL(fence.generation, 0U);
            BOOST_REQUIRE(database.MakeBatch()->Erase(DBKeys::PAYMASTER_SETUP_AUTHORIZATION));
            const auto damaged = database.m_records;
            BOOST_CHECK(batch.ReadPaymasterMaintenanceLedgerWithStatus(saved) == DatabaseReadStatus::READ_ERROR);
            BOOST_CHECK(database.m_records == damaged);
            BOOST_REQUIRE(database.MakeBatch()->Write(DBKeys::PAYMASTER_SETUP_AUTHORIZATION, fence));
        }
        Manager manager{true};
        paymaster_app::ProviderWorkGuard guard{manager, wallet.GetName(), identity.provider_id, false};
        BOOST_REQUIRE(guard.Acquired());
        if (migrate_first) {
            // A setup retry keeps its approved reservation across a true
            // shortfall and a later, unrelated wallet construction error.
            BOOST_REQUIRE(wallet.LockCoin({funding.GetHash(), 0}));
            paymaster_app::ContinuePoolPreparation(wallet);
            BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(saved));
            BOOST_REQUIRE_EQUAL(saved.records.size(), 1U);
            BOOST_CHECK(saved.records.front().preparation_error.rfind("PAYMASTER_POOL_WAITING_DGB:", 0) == 0);
            BOOST_REQUIRE(wallet.UnlockCoin({funding.GetHash(), 0}));
            const auto fee_limit = wallet.m_default_max_tx_fee;
            wallet.m_default_max_tx_fee = 1;
            paymaster_app::ContinuePoolPreparation(wallet);
            wallet.m_default_max_tx_fee = fee_limit;
            BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedger(saved));
            BOOST_REQUIRE_EQUAL(saved.records.size(), 1U);
            const auto& pending = saved.records.front();
            BOOST_CHECK(pending.preparation_error.rfind("PAYMASTER_DGB_TRANSACTION_FAILED:", 0) == 0);
            BOOST_CHECK(pending.operation_id == operation.operation_id);
            BOOST_CHECK(pending.state == ProviderMaintenanceState::PLANNED);
            BOOST_CHECK(pending.transaction_id.IsNull());
            BOOST_CHECK_EQUAL(pending.actual_fee.value, 0);
            BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
            BOOST_CHECK(broadcast_chain.submissions.empty());
        }
        paymaster_app::ContinuePoolPreparation(wallet);
        BOOST_REQUIRE(batch.ReadPaymasterMaintenanceLedgerWithStatus(saved) == DatabaseReadStatus::FOUND);
        BOOST_CHECK_EQUAL(saved.version, ProviderMaintenanceLedger::CURRENT_VERSION);
        BOOST_REQUIRE_EQUAL(saved.records.size(), 1U);
        BOOST_CHECK(saved.records.front().state == ProviderMaintenanceState::BROADCAST);
        BOOST_CHECK(!saved.records.front().transaction_id.IsNull());
        BOOST_CHECK_GT(saved.records.front().actual_fee.value, 0);
        BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 2U);
        BOOST_CHECK_EQUAL(broadcast_chain.submissions.size(), 1U);
        BOOST_REQUIRE_MESSAGE(CheckPaymasterProviderRestoreGuard(wallet, error), error);
    }
}

BOOST_AUTO_TEST_CASE(capacity_skips_full_carriers_and_preserves_bound_replay)
{
    ScopedPaymasterMockTime clock{112};
    for (const bool full_first : {true, false}) {
        CWallet wallet{m_node.chain.get(), full_first ? "full-carrier-first" : "full-carrier-last",
                       CreateMockableWalletDatabase()};
        {
            LOCK(wallet.cs_wallet);
            wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
            wallet.SetupDescriptorScriptPubKeyMans();
        }
        ProviderIdentityRecord identity;
        std::string error;
        BOOST_REQUIRE(CreatePaymasterIdentity(wallet, "Carrier headroom", 100, identity, error));
        ProviderPolicy policy;
        policy.funding_models = FUNDING_MODEL_USER_PAID;
        policy.fee_rate_bps = 50;
        policy.min_payment = DDCents{100};
        policy.max_payment = DDCents{1000000};
        policy.maximum_network_fee = DGBSatoshis{MIN_ADMISSION_DGB_SATOSHIS};
        policy.maximum_user_paid_service_fee = DDCents{1};
        BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 101, error));
        FundingSafetyLimits limits;
        limits.maximum_network_fee_per_transaction = policy.maximum_network_fee;
        limits.maximum_reserved_network_fee = DGBSatoshis{20000000};
        limits.maximum_network_fee_per_hour = DGBSatoshis{100000000};
        limits.maximum_network_fee_per_day = DGBSatoshis{1000000000};
        limits.maximum_completed_per_hour = 10;
        limits.maximum_completed_per_day = 100;
        ProviderSafetyPolicy safety;
        safety.user_paid = limits;
        safety.maximum_active_quotes_total = 10;
        safety.maximum_active_quotes_per_netgroup = 5;
        safety.maximum_active_quotes_per_recipient = 2;
        safety.maximum_quote_requests_per_netgroup_per_minute = 30;
        BOOST_REQUIRE(SetPaymasterProviderSafetyPolicy(wallet, safety, 101, error));

        CMutableTransaction parent;
        parent.SetDigiDollarType(::DD_TX_TRANSFER);
        parent.vin.emplace_back(COutPoint{uint256::ONE, 9});
        parent.vout.emplace_back(20000000, identity.identity_script);
        parent.vout.emplace_back(0, identity.identity_script);
        parent.vout.emplace_back(0, identity.identity_script);
        parent.vout.emplace_back(0, CScript{} << OP_RETURN << std::vector<unsigned char>{'D', 'D'}
            << CScriptNum(::DD_TX_TRANSFER)
            << CScriptNum(full_first ? MAX_DD_OUTPUT_CENTS : MAX_DD_OUTPUT_CENTS - 1)
            << CScriptNum(full_first ? MAX_DD_OUTPUT_CENTS - 1 : MAX_DD_OUTPUT_CENTS));
        const auto transaction = MakeTransactionRef(parent);
        {
            LOCK(wallet.cs_wallet);
            BOOST_REQUIRE(wallet.AddToWallet(transaction, TxStateInMempool{}));
        }
        ProviderPoolEntry dgb;
        dgb.outpoint = COutPoint{transaction->GetHash(), 0};
        dgb.purpose = PoolPurpose::OPERATIONAL;
        dgb.asset = PoolAsset::DGB;
        dgb.script_pub_key = identity.identity_script;
        dgb.dgb_value = DGBSatoshis{20000000};
        dgb.confirmation_height = 90;
        dgb.updated_at = 101;
        ProviderPoolEntry full = dgb;
        full.outpoint.n = full_first ? 1 : 2;
        full.asset = PoolAsset::DD_CARRIER;
        full.dgb_value = DGBSatoshis{0};
        full.carrier_value = DDCents{MAX_DD_OUTPUT_CENTS};
        ProviderPoolEntry usable = full;
        usable.outpoint.n = full_first ? 2 : 1;
        usable.carrier_value = DDCents{MAX_DD_OUTPUT_CENTS - 1};
        {
            LOCK(wallet.cs_wallet);
            // Internal DD protection prevents ordinary DGB use, while a
            // validated carrier operation may still use the token.
            BOOST_REQUIRE(wallet.LockDigiDollarCoin(full.outpoint));
            BOOST_REQUIRE(wallet.LockDigiDollarCoin(usable.outpoint));
        }
        BOOST_REQUIRE(SetPaymasterProviderPoolEntries(wallet, {full, dgb}, error));

        const auto full_counts = paymaster_app::CountLiquiditySlots(
            {full, dgb}, PoolPurpose::OPERATIONAL, PoolAsset::DD_CARRIER, 1, 0, &policy);
        BOOST_CHECK_EQUAL(full_counts.ready, 0U);
        BOOST_CHECK_EQUAL(full_counts.missing, 1U);
        BOOST_CHECK(IsPaymasterInputReserved(wallet, full.outpoint));
        PaymasterCapacityRequest request;
        request.genesis_hash = Params().GenesisBlock().GetHash();
        request.provider_id = identity.provider_id;
        request.request_id = "550e8400-e29b-41d4-a716-4466554400d4";
        request.session_id = uint256S("d4");
        request.client_nonce = uint256S("d5");
        request.funding_model = FundingModel::USER_PAID;
        request.requires_carrier = true;
        request.created_at = 110;
        request.expires_at = 170;
        const std::vector<unsigned char> netgroup{1, 2, 3, 4};
        PaymasterCapacityProof proof;
        std::vector<ProviderPoolEntry> reserved;
        const auto unchanged = GetMockableDatabase(wallet).m_records;
        BOOST_CHECK(!ReserveAndBuildPaymasterCapacityProof(wallet, identity, request,
            request.genesis_hash, request.genesis_hash, 100, 1, netgroup, 112, proof, reserved, error));
        BOOST_CHECK_EQUAL(error, "PAYMASTER_OPERATIONAL_SLOT_MISSING");
        BOOST_CHECK(GetMockableDatabase(wallet).m_records == unchanged);
        BOOST_REQUIRE(SetPaymasterProviderPoolEntries(wallet, {full, dgb, usable}, error));
        BOOST_REQUIRE_MESSAGE(ReserveAndBuildPaymasterCapacityProof(wallet, identity, request,
            request.genesis_hash, request.genesis_hash, 100, 1, netgroup, 112, proof, reserved, error), error);
        BOOST_REQUIRE(proof.liquidity_slots.front().carrier);
        BOOST_CHECK(proof.liquidity_slots.front().carrier->carrier.outpoint == usable.outpoint);
        std::vector<ProviderPoolEntry> pool;
        BOOST_REQUIRE(GetPaymasterProviderPoolEntries(wallet, pool));
        const auto full_entry = std::find_if(pool.begin(), pool.end(), [&](const auto& entry) {
            return entry.outpoint == full.outpoint;
        });
        BOOST_REQUIRE(full_entry != pool.end());
        BOOST_CHECK(full_entry->state == PoolEntryState::AVAILABLE);
        BOOST_CHECK(IsPaymasterInputReserved(wallet, full.outpoint));

        // New policy requires more headroom. It does not replace or silently
        // release the exact resource already bound by the saved proof.
        policy.maximum_user_paid_service_fee = DDCents{99};
        BOOST_REQUIRE(SetPaymasterProviderPolicy(wallet, policy, 113, error));
        const auto bound_counts = paymaster_app::CountLiquiditySlots(
            pool, PoolPurpose::OPERATIONAL, PoolAsset::DD_CARRIER, 1, 0, &policy);
        BOOST_CHECK_EQUAL(bound_counts.target_counted, 0U);
        BOOST_CHECK_EQUAL(bound_counts.missing, 1U);
        PaymasterCapacityProof retry;
        BOOST_REQUIRE_MESSAGE(ReserveAndBuildPaymasterCapacityProof(wallet, identity, request,
            request.genesis_hash, request.genesis_hash, 100, 1, netgroup, 113, retry, reserved, error), error);
        BOOST_CHECK(retry.snapshot_id == proof.snapshot_id);
        BOOST_CHECK(retry.identity_signature == proof.identity_signature);
        BOOST_CHECK(retry.liquidity_slots.front().carrier->carrier.outpoint == usable.outpoint);
        BOOST_CHECK(IsPaymasterInputReserved(wallet, usable.outpoint));
        BOOST_CHECK(IsPaymasterInputReserved(wallet, full.outpoint));
    }
}

BOOST_AUTO_TEST_SUITE_END()
} // namespace wallet
