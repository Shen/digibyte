// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#ifndef DIGIBYTE_WALLET_PAYMASTERPOOL_H
#define DIGIBYTE_WALLET_PAYMASTERPOOL_H
#include <paymaster/provider.h>
#include <wallet/paymasterresults.h>
namespace wallet {
class CWallet;
struct WalletContext;
void RunPaymasterPoolPreparation(WalletContext& context, CWallet& wallet);
namespace paymaster_app {
/** One read-only wallet observation. Missing amounts mean unavailable, not
 * zero. Selection and every spending authorization remain separate. */
struct ProviderFundingSnapshot {
    std::optional<CAmount> confirmed_dgb;
    std::optional<CAmount> available_dgb;
    std::optional<DigiDollar::Paymaster::DDCents> confirmed_dd;
    std::optional<DigiDollar::Paymaster::DDCents> pending_dd;
};
ProviderFundingSnapshot CaptureProviderFunding(CWallet& wallet);
DigiDollar::Paymaster::ProviderMaintenanceLedger ReadPreparationLedger(CWallet& wallet);
void WritePreparationLedger(CWallet& wallet, const DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger);
/** Save a cancelled setup-funding ledger and, atomically, revoke automatic
 * refill so it cannot recreate the cancelled capital. */
void CommitPreparationCancellation(CWallet& wallet, const DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger,
                                   int64_t now);
void CommitPoolPreparation(CWallet& wallet,
                           const DigiDollar::Paymaster::ProviderSetupAuthorization& authorization,
                           const DigiDollar::Paymaster::ProviderMaintenanceLedger& ledger);
PreparationFunding CapturePreparationFunding(CWallet& wallet, const DigiDollar::Paymaster::ProviderMaintenanceRecord& record);
std::vector<PreparationSnapshot> CapturePoolPreparation(CWallet& wallet);
void ContinuePoolPreparation(CWallet& wallet);
bool HasPendingPoolPreparation(CWallet& wallet);
} // namespace paymaster_app
} // namespace wallet
#endif // DIGIBYTE_WALLET_PAYMASTERPOOL_H
