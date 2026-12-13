// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef DIGIBYTE_WALLET_PAYMASTERDB_INTERNAL_H
#define DIGIBYTE_WALLET_PAYMASTERDB_INTERNAL_H

/** \file
 * Record codec templates shared by the paymasterdb*.cpp units only. Every
 * Paymaster record write or erase advances the rollback checkpoint in the
 * same database transaction and updates the derived caches.
 */

#include <wallet/paymastercheckpoint.h>
#include <wallet/paymasterfinancecache.h>
#include <wallet/walletdb.h>

#include <optional>
#include <string>
#include <utility>

namespace wallet {
// Each Paymaster mutation and its checkpoint share the same DB transaction.
// Standalone codecs get an implicit transaction; multi-record transitions use
// their caller's existing transaction and advance the external file once.
namespace paymaster_db {
void QueueCommitIndex(const WalletBatch* owner, WalletDatabase& database,
                      const uint256& key, std::optional<uint256> txid);
template <typename T> inline void QueueCommitRecord(const WalletBatch*, WalletDatabase&, const T&) {}
inline void QueueCommitRecord(const WalletBatch* owner, WalletDatabase& database,
                       const DigiDollar::Paymaster::ProviderCommitRecord& commit)
{
    QueueCommitIndex(owner, database, commit.commit_key, commit.final_txid);
}
template <typename K> inline void QueueCommitErase(const WalletBatch*, WalletDatabase&, const K&) {}
inline void QueueCommitErase(const WalletBatch* owner, WalletDatabase& database,
                      const std::pair<std::string, uint256>& key)
{
    if (key.first == DBKeys::PAYMASTER_PROVIDER_COMMIT) QueueCommitIndex(owner, database, key.second, std::nullopt);
}
} // namespace paymaster_db

template <typename K, typename T>
bool WalletBatch::WritePaymasterIC(const K& key, const T& value, bool overwrite)
{
    const bool own = !PaymasterCheckpointInTransaction(this);
    if (own && !TxnBegin()) return false;
    const bool written = PaymasterCheckpointWrite(this, *m_batch, m_database) &&
                         WriteIC(key, value, overwrite) &&
                         PaymasterCheckpointWrite(this, *m_batch, m_database);
    if (!written) {
        PaymasterCheckpointFailed(this);
        if (own) TxnAbort();
        return false;
    }
    QueuePaymasterFinanceRecord(this, m_database, value);
    paymaster_db::QueueCommitRecord(this, m_database, value);
    if (!own || TxnCommit()) return true;
    TxnAbort();
    return false;
}

template <typename K>
bool WalletBatch::ErasePaymasterIC(const K& key)
{
    const bool own = !PaymasterCheckpointInTransaction(this);
    if (own && !TxnBegin()) return false;
    const bool erased = PaymasterCheckpointWrite(this, *m_batch, m_database) && EraseIC(key);
    if (!erased) {
        PaymasterCheckpointFailed(this);
        if (own) TxnAbort();
        return false;
    }
    QueuePaymasterFinanceErase(this, m_database, key);
    paymaster_db::QueueCommitErase(this, m_database, key);
    if (!own || TxnCommit()) return true;
    TxnAbort();
    return false;
}

template <typename K, typename T>
DatabaseReadStatus WalletBatch::ReadPaymasterVersionedRecord(const K& key,
                                                              T& value)
{
    value = T{};
    const DatabaseReadStatus status = m_batch->ReadWithStatus(key, value);
    // Deserialization of an authentic shortened old layout may stop after its
    // leading version field. Preserve that distinction instead of treating the
    // record as absent or as an unspecified storage failure.
    if ((status == DatabaseReadStatus::FOUND ||
         status == DatabaseReadStatus::READ_ERROR) &&
        value.version != T::CURRENT_VERSION) {
        return DatabaseReadStatus::UNSUPPORTED_VERSION;
    }
    return status;
}
} // namespace wallet

#endif // DIGIBYTE_WALLET_PAYMASTERDB_INTERNAL_H
