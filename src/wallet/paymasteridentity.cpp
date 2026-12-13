// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file
 * Creation and retrieval of the wallet-scoped persistent provider identity.
 * Provider operation requires a descriptor wallet with local private keys so
 * identity and BIP86 control proofs never depend on an external signer.
 */

#include <wallet/paymasteridentity.h>
#include <wallet/paymastercheckpoint.h>

#include <chainparams.h>
#include <key.h>
#include <paymaster/directory.h>
#include <paymaster/reservation.h>
#include <script/signingprovider.h>
#include <serialize.h>
#include <script/standard.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <algorithm>
#include <limits>
#include <vector>

namespace wallet {
using DigiDollar::Paymaster::ProviderBackupStatus;
using DigiDollar::Paymaster::ProviderIdentityRecord;

/** Move the non-blocking backup reminder forward in the same database
 * transaction as a material provider-configuration change. No backup path or
 * filename is stored, and ordinary runtime/accounting updates do not call this
 * helper. */
bool WritePaymasterProviderBackupReminder(WalletBatch& batch,
                                          const ProviderIdentityRecord& identity,
                                          int64_t now,
                                          std::string& error)
{
    ProviderBackupStatus status;
    const auto read = batch.ReadPaymasterBackupStatusWithStatus(status);
    if (read != DatabaseReadStatus::FOUND) {
        if (read != DatabaseReadStatus::NOT_FOUND) {
            error = "PAYMASTER_INVALID_BACKUP_STATUS";
            return false;
        }
        status.genesis_hash = Params().GenesisBlock().GetHash();
        status.provider_id = identity.provider_id;
        status.identity_created_at = identity.created_at;
    }
    if (status.genesis_hash != Params().GenesisBlock().GetHash() ||
        status.provider_id != identity.provider_id) {
        error = "PAYMASTER_BACKUP_STATUS_BINDING_MISMATCH";
        return false;
    }
    // Configuration writes and backups can happen within the same timestamp
    // second. Advance past every completed backup marker so an immediately
    // following material change cannot accidentally appear protected by the
    // older backup. Saturation keeps corrupted or extreme timestamps from
    // wrapping around.
    status.reminder_updated_at = std::max(
        {status.reminder_updated_at, now,
         DigiDollar::Paymaster::SaturatingAddSeconds(status.last_successful_backup_at, 1),
         DigiDollar::Paymaster::SaturatingAddSeconds(status.external_backup_acknowledged_at, 1)});
    if (!DigiDollar::Paymaster::ValidateProviderBackupStatus(status, error) ||
        !batch.WritePaymasterBackupStatus(status)) {
        if (error.empty()) error = "PAYMASTER_BACKUP_STATUS_DATABASE_WRITE";
        return false;
    }
    return true;
}

bool MarkPaymasterProviderRestored(WalletDatabase& database, bool& guarded, std::string& error)
{
    error.clear();
    guarded = false;
    WalletBatch batch{database};
    ProviderIdentityRecord identity;
    const auto status = batch.ReadPaymasterIdentityWithStatus(identity);
    if (status == DatabaseReadStatus::NOT_FOUND) return true;
    if (status != DatabaseReadStatus::FOUND) {
        error = "PAYMASTER_PROVIDER_RESTORE_IDENTITY_INVALID";
        return false;
    }
    ProviderIdentityRecord previous;
    const auto guard_status = batch.ReadPaymasterRestoreGuardWithStatus(previous);
    if (guard_status == DatabaseReadStatus::FOUND && previous.provider_id == identity.provider_id) {
        guarded = true;
        return true;
    }
    if (guard_status != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED";
        return false;
    }
    if (!batch.TxnBegin()) {
        error = "PAYMASTER_PROVIDER_RESTORE_DATABASE_WRITE";
        return false;
    }
    if (!batch.WritePaymasterRestoreGuard(identity) || !batch.TxnCommit()) {
        batch.TxnAbort();
        error = "PAYMASTER_PROVIDER_RESTORE_DATABASE_WRITE";
        return false;
    }
    guarded = true;
    return true;
}

namespace {
const std::string CLIENT_RESTORE_KEY{"pmclientrestore"};

struct ClientRestoreMarker {
    static constexpr uint8_t CURRENT_VERSION{1};
    uint8_t version{CURRENT_VERSION};
    int64_t restored_at{0};
    SERIALIZE_METHODS(ClientRestoreMarker, obj) { READWRITE(obj.version, obj.restored_at); }
};

int64_t ClientRestoreHorizon(WalletDatabase& database, bool& has_client_session)
{
    WalletBatch batch{database};
    int64_t horizon{0};
    std::string after;
    do {
        std::vector<DigiDollar::Paymaster::PaymentSession> sessions;
        std::string next;
        if (!batch.ListPaymasterSessionsPage(after, 100, 100 * 8192, sessions, next)) {
            // An unreadable page gives no upper bound for session creation times.
            has_client_session = true;
            return std::numeric_limits<int64_t>::max();
        }
        for (const auto& session : sessions) {
            if (session.provider_side) continue;
            has_client_session = true;
            horizon = std::max(horizon, session.created_at);
        }
        after = std::move(next);
    } while (!after.empty());
    return horizon;
}
} // namespace

bool MarkPaymasterClientRestored(WalletDatabase& database, int64_t now, bool& marked, std::string& error)
{
    error.clear();
    marked = false;
    if (now <= 0) {
        error = "PAYMASTER_CLIENT_RESTORE_MARKER_INVALID";
        return false;
    }
    int64_t previous{0};
    if (!ReadPaymasterClientRestoredAt(database, previous, error)) return false;
    // Always mark: a backup without client sessions can still predate a
    // session the original wallet created later, so a missing request no
    // longer proves that it never existed.
    bool had_client_session{false};
    const int64_t horizon = ClientRestoreHorizon(database, had_client_session);
    // Preserve the last restore and cover backup records created before a clock rollback.
    const ClientRestoreMarker marker{ClientRestoreMarker::CURRENT_VERSION, std::max({previous, now, horizon})};
    auto batch = database.MakeBatch();
    if (!batch->TxnBegin()) {
        error = "PAYMASTER_CLIENT_RESTORE_DATABASE_WRITE";
        return false;
    }
    if (!batch->Write(CLIENT_RESTORE_KEY, marker) || !batch->TxnCommit()) {
        batch->TxnAbort();
        error = "PAYMASTER_CLIENT_RESTORE_DATABASE_WRITE";
        return false;
    }
    marked = had_client_session;
    return true;
}

bool ReadPaymasterClientRestoredAt(WalletDatabase& database, int64_t& restored_at, std::string& error)
{
    error.clear();
    restored_at = 0;
    ClientRestoreMarker marker;
    const auto status = database.MakeBatch()->ReadWithStatus(CLIENT_RESTORE_KEY, marker);
    if (status == DatabaseReadStatus::NOT_FOUND) return true;
    if (status != DatabaseReadStatus::FOUND || marker.version != ClientRestoreMarker::CURRENT_VERSION ||
        marker.restored_at <= 0) {
        error = "PAYMASTER_CLIENT_RESTORE_MARKER_INVALID";
        return false;
    }
    restored_at = marker.restored_at;
    return true;
}

bool CheckPaymasterProviderRestoreGuard(const CWallet& wallet, std::string& error)
{
    error.clear();
    LOCK(wallet.cs_wallet);
    ProviderIdentityRecord identity;
    const auto status = WalletBatch{wallet.GetDatabase()}.ReadPaymasterRestoreGuardWithStatus(identity);
    if (status == DatabaseReadStatus::NOT_FOUND) return CheckPaymasterCheckpoint(wallet.GetDatabase(), error);
    // Presence, storage errors and future layouts all prohibit new signing.
    // Neither saved settings, time passage nor a backup acknowledgement can
    // establish that an old backup includes every externally held signature.
    error = "PAYMASTER_PROVIDER_RESTORE_REVIEW_REQUIRED";
    return false;
}

bool CheckPaymasterProviderWallet(const CWallet& wallet, std::string& error)
{
    error.clear();
    if (!wallet.IsWalletFlagSet(WALLET_FLAG_DESCRIPTORS)) {
        error = "PAYMASTER_PROVIDER_REQUIRES_DESCRIPTOR_WALLET";
        return false;
    }
    if (wallet.IsWalletFlagSet(WALLET_FLAG_DISABLE_PRIVATE_KEYS)) {
        error = "PAYMASTER_PROVIDER_REQUIRES_PRIVATE_KEYS";
        return false;
    }
    if (wallet.IsWalletFlagSet(WALLET_FLAG_EXTERNAL_SIGNER)) {
        error = "PAYMASTER_PROVIDER_REJECTS_EXTERNAL_SIGNER";
        return false;
    }
    return true;
}

bool GetPaymasterIdentity(const CWallet& wallet, ProviderIdentityRecord& identity)
{
    LOCK(wallet.cs_wallet);
    return WalletBatch{wallet.GetDatabase()}.ReadPaymasterIdentity(identity);
}

bool GetPaymasterIdentityKey(CWallet& wallet,
                             CKey& key,
                             ProviderIdentityRecord& identity,
                             std::string& error)
{
    using namespace DigiDollar::Paymaster;
    error.clear();
    LOCK(wallet.cs_wallet);
    if (!CheckPaymasterProviderWallet(wallet, error) ||
        !CheckPaymasterProviderRestoreGuard(wallet, error)) return false;
    if (wallet.IsLocked()) {
        error = "PAYMASTER_WALLET_LOCKED";
        return false;
    }
    if (!WalletBatch{wallet.GetDatabase()}.ReadPaymasterIdentity(identity)) {
        error = "PAYMASTER_IDENTITY_NOT_FOUND";
        return false;
    }
    for (ScriptPubKeyMan* spk_man : wallet.GetScriptPubKeyMans(identity.identity_script)) {
        auto* descriptor = dynamic_cast<DescriptorScriptPubKeyMan*>(spk_man);
        if (!descriptor) continue;
        auto provider = descriptor->GetSigningProviderWithKeys(identity.identity_script);
        if (provider && provider->GetKeyByXOnly(identity.identity_key, key) && key.IsValid() &&
            XOnlyPubKey{key.GetPubKey()} == identity.identity_key) return true;
    }
    error = "PAYMASTER_IDENTITY_KEY_UNAVAILABLE";
    return false;
}

bool CreatePaymasterIdentity(CWallet& wallet,
                             const std::string& display_name,
                             int64_t now,
                             ProviderIdentityRecord& identity,
                             std::string& error)
{
    using namespace DigiDollar::Paymaster;
    error.clear();
    LOCK(wallet.cs_wallet);
    if (!CheckPaymasterProviderWallet(wallet, error)) return false;
    if (!IsValidPaymasterDisplayName(display_name) || now <= 0) {
        error = "PAYMASTER_INVALID_IDENTITY_METADATA";
        return false;
    }
    if (wallet.IsLocked()) {
        error = "PAYMASTER_WALLET_LOCKED";
        return false;
    }
    WalletBatch batch{wallet.GetDatabase()};
    if (batch.ReadPaymasterIdentity(identity)) return true;

    const auto destination = wallet.GetNewDestination(OutputType::BECH32M, "Paymaster identity");
    if (!destination) {
        error = "PAYMASTER_IDENTITY_DESTINATION_UNAVAILABLE";
        return false;
    }
    const auto* taproot = std::get_if<WitnessV1Taproot>(&*destination);
    if (!taproot) {
        error = "PAYMASTER_IDENTITY_NOT_BIP86";
        return false;
    }
    const CScript script = GetScriptForDestination(*destination);
    const XOnlyPubKey output_key{*taproot};
    for (ScriptPubKeyMan* spk_man : wallet.GetScriptPubKeyMans(script)) {
        auto* descriptor = dynamic_cast<DescriptorScriptPubKeyMan*>(spk_man);
        if (!descriptor) continue;
        auto provider = descriptor->GetSigningProviderWithKeys(script);
        TaprootSpendData spend_data;
        CKey key;
        if (!provider || !provider->GetTaprootSpendData(output_key, spend_data) ||
            !spend_data.internal_key.IsFullyValid() || !spend_data.merkle_root.IsNull() ||
            !spend_data.scripts.empty() ||
            !provider->GetKeyByXOnly(spend_data.internal_key, key) || !key.IsValid()) continue;

        identity.provider_id = GetPaymasterId(spend_data.internal_key);
        identity.identity_key = spend_data.internal_key;
        identity.identity_script = script;
        identity.display_name = display_name;
        identity.created_at = now;
        ProviderBackupStatus backup_status;
        backup_status.genesis_hash = Params().GenesisBlock().GetHash();
        backup_status.provider_id = identity.provider_id;
        backup_status.identity_created_at = now;
        backup_status.reminder_updated_at = now;
        ProviderFinanceLedger finance_ledger;
        finance_ledger.genesis_hash = Params().GenesisBlock().GetHash();
        finance_ledger.provider_id = identity.provider_id;
        finance_ledger.history_complete_from = now;
        finance_ledger.updated_at = now;
        std::string ledger_error;
        if (!RebuildProviderFinanceDailyTotals(finance_ledger, ledger_error)) {
            identity = {};
            error = ledger_error;
            return false;
        }
        if (!batch.TxnBegin()) {
            identity = {};
            error = "PAYMASTER_IDENTITY_DATABASE_BEGIN";
            return false;
        }
        if (!batch.WritePaymasterIdentity(identity, false) ||
            !batch.WritePaymasterBackupStatus(backup_status, false) ||
            !batch.WritePaymasterFinanceLedger(finance_ledger, false)) {
            batch.TxnAbort();
            identity = {};
            error = "PAYMASTER_IDENTITY_DATABASE_WRITE";
            return false;
        }
        if (!batch.TxnCommit()) {
            identity = {};
            error = "PAYMASTER_IDENTITY_DATABASE_COMMIT";
            return false;
        }
        return true;
    }
    error = "PAYMASTER_IDENTITY_KEY_UNAVAILABLE";
    return false;
}

static bool StoreStandaloneBackupStatus(const CWallet& wallet, const ProviderBackupStatus& status,
                                        bool overwrite, std::string& error)
{
    AssertLockHeld(wallet.cs_wallet);
    if (WalletBatch{wallet.GetDatabase()}.WritePaymasterBackupStatus(status, overwrite)) return true;
    error = PaymasterCheckpointIntentMayBeCommitted(wallet.GetDatabase())
        ? "PAYMASTER_PROVIDER_CHECKPOINT_REVIEW_REQUIRED" : "PAYMASTER_BACKUP_STATUS_DATABASE_WRITE";
    return false;
}

bool GetPaymasterProviderBackupStatus(const CWallet& wallet,
                                      ProviderBackupStatus& status,
                                      int64_t now,
                                      std::string& error, bool persist)
{
    error.clear();
    LOCK(wallet.cs_wallet);
    WalletBatch batch{wallet.GetDatabase()};
    ProviderIdentityRecord identity;
    const auto identity_read = batch.ReadPaymasterIdentityWithStatus(identity);
    if (identity_read != DatabaseReadStatus::FOUND) {
        error = identity_read == DatabaseReadStatus::NOT_FOUND ? "PAYMASTER_IDENTITY_NOT_FOUND" : "PAYMASTER_INVALID_IDENTITY";
        return false;
    }
    const auto read = batch.ReadPaymasterBackupStatusWithStatus(status);
    if (read == DatabaseReadStatus::FOUND) {
        if (status.genesis_hash != Params().GenesisBlock().GetHash() ||
            status.provider_id != identity.provider_id) {
            error = "PAYMASTER_BACKUP_STATUS_BINDING_MISMATCH";
            return false;
        }
        return true;
    }
    if (read != DatabaseReadStatus::NOT_FOUND) {
        error = "PAYMASTER_INVALID_BACKUP_STATUS";
        return false;
    }
    // Wallets created before the reminder feature have no trustworthy proof
    // of a post-identity backup. Start with a visible, non-blocking reminder.
    status = {};
    status.genesis_hash = Params().GenesisBlock().GetHash();
    status.provider_id = identity.provider_id;
    status.identity_created_at = identity.created_at;
    status.reminder_updated_at = std::max(identity.created_at, now);
    return !persist || StoreStandaloneBackupStatus(wallet, status, /*overwrite=*/false, error);
}

bool MarkPaymasterProviderBackupCompleted(const CWallet& wallet,
                                          int64_t now,
                                          std::string& error)
{
    LOCK(wallet.cs_wallet);
    ProviderBackupStatus status;
    if (!GetPaymasterProviderBackupStatus(wallet, status, now, error, /*persist=*/false)) {
        // A wallet without a provider identity has no Paymaster reminder to
        // update; its ordinary backup remains successful.
        return error == "PAYMASTER_IDENTITY_NOT_FOUND";
    }
    status.last_successful_backup_at = std::max(
        status.last_successful_backup_at, now);
    return StoreStandaloneBackupStatus(wallet, status, /*overwrite=*/true, error);
}

bool AcknowledgePaymasterProviderExternalBackup(CWallet& wallet,
                                                int64_t now,
                                                std::string& error)
{
    LOCK(wallet.cs_wallet);
    ProviderBackupStatus status;
    if (!GetPaymasterProviderBackupStatus(wallet, status, now, error, /*persist=*/false)) return false;
    status.external_backup_acknowledged_at = std::max(
        status.external_backup_acknowledged_at, now);
    return StoreStandaloneBackupStatus(wallet, status, /*overwrite=*/true, error);
}

} // namespace wallet
