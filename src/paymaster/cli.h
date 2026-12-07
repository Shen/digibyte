// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.
#ifndef DIGIBYTE_PAYMASTER_CLI_H
#define DIGIBYTE_PAYMASTER_CLI_H

#include <paymaster/setup.h>

#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <univalue.h>

class ArgsManager;

namespace DigiDollar::Paymaster {
/** Reuse the CLI's existing transport, authentication and argument conversion. */
using CliRpc = std::function<UniValue(const std::string&, const UniValue&, const std::optional<std::string>&)>;
int RunCli(bool setup, const ArgsManager& args, const std::string& rpc_host, const CliRpc& rpc);
/** Review capacity presets without changing saved settings or approval flags. */
UniValue SetupSelectLiquidity(std::istream& input, std::ostream& output, const UniValue& current, bool user_paid);
/** Proposed CLI defaults only: callers must obtain explicit approval to apply. */
SetupChoices SetupCliDefaults(const UniValue& snapshot);
struct SetupMenuItem {
    std::string value, title, explanation;
};
struct SetupField {
    std::string key, title, explanation, unit;
    int decimals;
    int64_t minimum, maximum, increment{1};
};
const std::vector<SetupField>& SetupFields();
std::string SetupPrompt(std::istream& input, std::ostream& output, const std::string& label, const std::string& current = {});
/** An empty current value requires an explicit selection; Enter cannot select a model. */
std::string SetupSelect(std::istream& input, std::ostream& output, const std::string& label, const std::vector<SetupMenuItem>& items, const std::string& current);
bool SetupConfirm(std::istream& input, std::ostream& output, const std::string& label);
int64_t SetupReadNumber(std::istream& input, std::ostream& output, const SetupField& field, int64_t current);

enum class SetupWalletOpenResult { LOADED, MISSING, CANCELLED };
/** Setup-only wallet opening. Loading requires confirmation; uncertain replies
 * are observed once, never retried or replaced by wallet creation. */
SetupWalletOpenResult OpenSetupWallet(std::istream& input, std::ostream& output,
    const std::string& wallet, const CliRpc& rpc);
/** Explicit, wallet-bound recovery review; never starts a provider or retries execution. */
bool RunBackupAdoption(std::istream& input, std::ostream& output, const std::string& wallet, const UniValue& snapshot, const CliRpc& rpc);
} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_CLI_H
