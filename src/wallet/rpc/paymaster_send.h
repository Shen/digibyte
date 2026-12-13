// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef DIGIBYTE_WALLET_RPC_PAYMASTER_SEND_H
#define DIGIBYTE_WALLET_RPC_PAYMASTER_SEND_H

#include <consensus/amount.h>
#include <paymaster/types.h>
#include <primitives/transaction.h>
#include <univalue.h>

#include <optional>
#include <string>
#include <vector>

class DigiDollarWallet;
class JSONRPCRequest;

namespace wallet {
class CWallet;

/** Shared DigiDollar send options; not persisted session state. */
struct PaymasterSendOptions {
    DigiDollar::Paymaster::FeeMode fee_mode{DigiDollar::Paymaster::FeeMode::DGB};
    bool subtract_paymaster_fee_from_amount{false};
    bool send_all_spendable_dd{false};
    UniValue send_options{UniValue::VOBJ};
};

PaymasterSendOptions ParsePaymasterSendOptions(const UniValue& value);

/** Adapt Paymaster-capable sends through the native payment service. Only an
 * explicit ordinary DGB-funded transfer returns nullopt for direct execution.
 * Call after wallet synchronization and ordinary address/amount validation.
 */
std::optional<UniValue> PrepareDigiDollarFeeFunding(
    const JSONRPCRequest& request, CWallet& wallet, DigiDollarWallet& dd_wallet,
    const std::string& addressStr, CAmount amount,
    const PaymasterSendOptions& options, const std::vector<COutPoint>* preset_dd_inputs,
    const std::vector<DigiDollar::Paymaster::PaymentBatchRecipient>& recipients = {});
/** Ordinary DD affordability for senddigidollar and sendmanydigidollar.
 * Unreadable reservation state is reported as unavailable, never as a
 * zero balance. */
void CheckDigiDollarSpendable(const DigiDollarWallet& dd_wallet, CAmount amount);
} // namespace wallet

#endif // DIGIBYTE_WALLET_RPC_PAYMASTER_SEND_H
