// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/** \file Persistent BIP86 provider identity creation and signing. */

#ifndef DIGIBYTE_WALLET_PAYMASTERIDENTITY_H
#define DIGIBYTE_WALLET_PAYMASTERIDENTITY_H

#include <paymaster/provider.h>

#include <string>

class CKey;

namespace wallet {

class CWallet;
class WalletBatch;
class WalletDatabase;

bool CheckPaymasterProviderWallet(const CWallet& wallet, std::string& error);

/** Called on the copied database BEFORE LoadWallet can run autostart or
 * maintenance. A chain rescan cannot recover withheld signatures or lost
 * spending approvals. Client-only backups are unchanged. */
bool MarkPaymasterProviderRestored(WalletDatabase& database, bool& guarded, std::string& error);

/** Called on the copied database next to MarkPaymasterProviderRestored. A
 * backup can predate a signature the user gave later, so local records can no
 * longer prove that a client session open before this restore stayed
 * unsigned, nor that a request missing from the backup never existed. Always
 * writes the restore time (keeping the latest); marked reports whether a
 * client session, or an unreadable session page, exists. It blocks no action.
 * A wallet file copied back without restorewallet carries no marker. */
bool MarkPaymasterClientRestored(WalletDatabase& database, int64_t now, bool& marked, std::string& error);
/** restored_at is 0 without a marker. Unknown versions and read failures
 * return PAYMASTER_CLIENT_RESTORE_MARKER_INVALID. */
bool ReadPaymasterClientRestoredAt(WalletDatabase& database, int64_t& restored_at, std::string& error);

/** Gate new provider authority and reserve spending. Malformed or unsupported
 * markers fail closed. Exact, already durable signed recovery does not call
 * this gate and remains available without creating any new signature. The
 * marker survives file copying and renaming. A reviewed current-backup
 * adoption may remove it only while advancing the independent checkpoint;
 * each subsequent explicit restore installs the guard again. Unmarked wallet-only rollback
 * is additionally checked against the provider/network checkpoint outside
 * the wallet. Initial enrollment is a trusted baseline, not a history proof. */
bool CheckPaymasterProviderRestoreGuard(const CWallet& wallet, std::string& error, bool allow_expiry_reconciliation = false);
/** Refuse new fee authority while released reservations require reorg recovery. */
bool CheckPaymasterExpiryReorg(const CWallet& wallet, bool provider_side, std::string& error);

bool CreatePaymasterIdentity(CWallet& wallet,
                             const std::string& display_name,
                             int64_t now,
                             DigiDollar::Paymaster::ProviderIdentityRecord& identity,
                             std::string& error);

bool GetPaymasterIdentity(const CWallet& wallet,
                          DigiDollar::Paymaster::ProviderIdentityRecord& identity);

bool GetPaymasterIdentityKey(CWallet& wallet,
                             CKey& key,
                             DigiDollar::Paymaster::ProviderIdentityRecord& identity,
                             std::string& error);

/** Return the provider-wallet backup reminder, creating a conservative
 * reminder for pre-feature identities that do not have metadata yet.
 * persist=false returns that reminder without writing missing metadata. */
bool GetPaymasterProviderBackupStatus(
    const CWallet& wallet,
    DigiDollar::Paymaster::ProviderBackupStatus& status,
    int64_t now,
    std::string& error, bool persist = true);

/** Renew the reminder in the caller's material-configuration transaction. */
bool WritePaymasterProviderBackupReminder(
    WalletBatch& batch,
    const DigiDollar::Paymaster::ProviderIdentityRecord& identity,
    int64_t now, std::string& error);

/** Record a successful full-wallet backup without retaining its path. */
bool MarkPaymasterProviderBackupCompleted(const CWallet& wallet,
                                          int64_t now,
                                          std::string& error);

/** Acknowledge that an operator uses an external full-wallet backup flow. */
bool AcknowledgePaymasterProviderExternalBackup(CWallet& wallet,
                                                int64_t now,
                                                std::string& error);

} // namespace wallet

#endif // DIGIBYTE_WALLET_PAYMASTERIDENTITY_H
