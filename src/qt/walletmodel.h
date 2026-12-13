// Copyright (c) 2011-2022 The Bitcoin Core developers
// Copyright (c) 2014-2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef DIGIBYTE_QT_WALLETMODEL_H
#define DIGIBYTE_QT_WALLETMODEL_H

#if defined(HAVE_CONFIG_H)
#include <config/digibyte-config.h>
#endif

#include <key.h>

#include <qt/walletmodeltransaction.h>
#include <qt/walletasync.h>

#include <interfaces/wallet.h>
#include <support/allocators/secure.h>
#include <univalue.h>

#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <QObject>
#include <QElapsedTimer>

enum class OutputType;

class AddressTableModel;
class ClientModel;
class OptionsModel;
class PlatformStyle;
class RecentRequestsTableModel;
class SendCoinsRecipient;
class TransactionTableModel;
class WalletModelTransaction;

class CKeyID;
class COutPoint;
class CPubKey;
class uint256;

namespace interfaces {
class Node;
} // namespace interfaces
namespace wallet {
class CCoinControl;
} // namespace wallet

QT_BEGIN_NAMESPACE
class QTimer;
QT_END_NAMESPACE

/** Interface to DigiByte wallet from Qt view code. */
class WalletModel : public QObject
{
    Q_OBJECT

public:
    explicit WalletModel(std::unique_ptr<interfaces::Wallet> wallet, ClientModel& client_model, const PlatformStyle *platformStyle, QObject *parent = nullptr);
    ~WalletModel();

    enum StatusCode // Returned by sendCoins
    {
        OK,
        InvalidAmount,
        InvalidAddress,
        AmountExceedsBalance,
        AmountWithFeeExceedsBalance,
        DuplicateAddress,
        TransactionCreationFailed, // Error returned when wallet is still locked
        AbsurdFee,
        ConsolidationPending
    };

    enum EncryptionStatus
    {
        NoKeys,       // wallet->IsWalletFlagSet(WALLET_FLAG_DISABLE_PRIVATE_KEYS)
        Unencrypted,  // !wallet->IsCrypted()
        Locked,       // wallet->IsCrypted() && wallet->IsLocked()
        Unlocked      // wallet->IsCrypted() && !wallet->IsLocked()
    };

    OptionsModel* getOptionsModel() const;
    AddressTableModel* getAddressTableModel() const;
    TransactionTableModel* getTransactionTableModel() const;
    RecentRequestsTableModel* getRecentRequestsTableModel() const;

    EncryptionStatus getEncryptionStatus() const;

    // Check address for validity
    bool validateAddress(const QString& address) const;

    // Return status record for SendCoins, contains error id + information
    struct SendCoinsReturn
    {
        SendCoinsReturn(StatusCode _status = OK, QString _reasonCommitFailed = "")
            : status(_status),
              reasonCommitFailed(_reasonCommitFailed)
        {
        }
        StatusCode status;
        QString reasonCommitFailed;
    };

    // prepare transaction for getting txfee before sending coins
    SendCoinsReturn prepareTransaction(WalletModelTransaction &transaction, const wallet::CCoinControl& coinControl);

    // Send coins to a list of recipients
    void sendCoins(WalletModelTransaction& transaction);

    // Wallet encryption
    bool setWalletEncrypted(const SecureString& passphrase);
    // Passphrase only needed when unlocking
    bool setWalletLocked(bool locked, const SecureString &passPhrase=SecureString());
    bool changePassphrase(const SecureString &oldPass, const SecureString &newPass);

    // RAII object for unlocking wallet, returned by requestUnlock()
    class UnlockContext
    {
    public:
        UnlockContext(std::shared_ptr<interfaces::Wallet> wallet, bool valid, bool relock);
        ~UnlockContext();

        bool isValid() const { return valid; }

        // Disable unused copy/move constructors/assignments explicitly.
        UnlockContext(const UnlockContext&) = delete;
        UnlockContext(UnlockContext&&) = delete;
        UnlockContext& operator=(const UnlockContext&) = delete;
        UnlockContext& operator=(UnlockContext&&) = delete;

    private:
        /** Keep the wallet interface alive until an asynchronous operation has
         * released its unlock lease. The GUI model may be destroyed first when
         * its wallet is closed. */
        std::shared_ptr<interfaces::Wallet> wallet;
        const bool valid;
        const bool relock;
    };

    UnlockContext requestUnlock();

    bool bumpFee(uint256 hash, uint256& new_hash);
    bool displayAddress(std::string sAddress) const;

    static bool isWalletEnabled();

    interfaces::Node& node() const { return m_node; }
    interfaces::Wallet& wallet() const { return *m_wallet; }
    /** Retain the interface while a bounded background operation completes. */
    std::shared_ptr<interfaces::Wallet> walletShared() const { return m_wallet; }
    ClientModel& clientModel() const { return *m_client_model; }
    void setClientModel(ClientModel* client_model);

    QString getWalletName() const;
    QString getDisplayName() const;

    bool isMultiwallet() const;

    void refresh(bool pk_hash_only = false);

    uint256 getLastBlockProcessed() const;

    // Retrieve the cached wallet balance
    interfaces::WalletBalances getCachedBalance() const;

    // Query eligible wallet inputs using the supplied coin control, excluding
    // unavailable reserves instead of using the cached ownership balance.
    CAmount getAvailableBalance(const wallet::CCoinControl* control);

    // DigiDollar specific methods
    struct DigiDollarSendResult
    {
        DigiDollarSendResult(StatusCode _status = OK, QString _txid = "", QString _reasonFailed = "", bool submitted = false)
            : status(_status), txid(_txid), reasonFailed(_reasonFailed), submittedForRelay(submitted) {}
        StatusCode status;
        QString txid;
        QString reasonFailed;
        bool submittedForRelay;
    };

    struct DigiDollarMintResult
    {
        DigiDollarMintResult(StatusCode _status = OK, QString _txid = "", QString _positionId = "", QString _reasonFailed = "", CAmount _collateralLocked = 0)
            : status(_status), txid(_txid), positionId(_positionId), reasonFailed(_reasonFailed), collateralLocked(_collateralLocked) {}
        StatusCode status;
        QString txid;
        QString positionId;
        QString reasonFailed;
        CAmount collateralLocked;  // Amount of DGB locked as collateral (in satoshis)
    };

    struct DigiDollarRedeemResult
    {
        DigiDollarRedeemResult(StatusCode _status = OK, QString _txid = "", QString _reasonFailed = "")
            : status(_status), txid(_txid), reasonFailed(_reasonFailed) {}
        StatusCode status;
        QString txid;
        QString reasonFailed;
    };

    //! Check the actual DigiDollar input selection without creating or sending a transaction.
    QString getDigiDollarTransferError(const QString& address, CAmount amount,
                                     const std::vector<COutPoint>* preset_dd_inputs = nullptr) const;

    // Send DigiDollar to an address
    DigiDollarSendResult sendDigiDollar(const QString& address, CAmount amount, const QString& comment = "",
                                        const std::vector<COutPoint>* preset_dd_inputs = nullptr);

    // Mint DigiDollar with collateral
    DigiDollarMintResult mintDigiDollar(CAmount ddAmount, int lockTier);

    //! Empty when this wallet supports minting, including while it is locked.
    QString getDigiDollarMintWalletError() const;

    // Redeem DigiDollar position
    DigiDollarRedeemResult redeemDigiDollar(const QString& positionId, CAmount amount, const QString& redeemAddress = "");

    struct DigiDollarBalanceSummary
    {
        CAmount available{0};
        CAmount confirmed_total{0};
        CAmount paymaster_reserved{0};
        CAmount pending{0};
        bool availability_known{true};
    };

    /** Read spendable DD away from Qt's event thread, retaining the wallet
     * until the read finishes. The callback runs on this model's thread. */
    using DigiDollarBalanceCallback = std::function<void(CAmount balance, QString error)>;
    void getDigiDollarBalanceAsync(DigiDollarBalanceCallback callback);

    // Get a consistent balance breakdown for ordinary wallet actions and display.
    // Availability must be known before comparing the available amount with a payment.
    DigiDollarBalanceSummary getDigiDollarBalanceSummary() const;

    /** Read the Paymaster-aware balance breakdown and collateral off the GUI
     * thread. Errors do not represent a zero balance. */
    using DigiDollarOverviewCallback = std::function<void(DigiDollarBalanceSummary balances, CAmount collateral, QString mint_error, QString error)>;
    void getDigiDollarOverviewAsync(DigiDollarOverviewCallback callback);

    // Get pending (unconfirmed but trusted) DigiDollar balance
    CAmount getPendingDigiDollarBalance() const;

    // Get locked collateral amount
    CAmount getLockedCollateral() const;

    //! Cached ordinary DGB availability; unknown is distinct from zero.
    std::optional<CAmount> getSpendableDGBBalance() const;

    //! Ordinary DGB ownership breakdown, using the shared display snapshot.
    QString getDGBBalanceSummary(bool include_available = true) const;

    // Validate DigiDollar address
    bool validateDigiDollarAddress(const QString& address) const;

    // Calculate required collateral for minting
    CAmount calculateRequiredCollateral(CAmount ddAmount, int lockTier) const;

    // Execute RPC command (for DigiDollar widgets)
    UniValue executeRpc(const std::string& command, const UniValue& params) const;

    /**
     * Execute a wallet-scoped RPC away from the GUI thread and deliver its
     * result back on this object's thread. Paymaster workflows use this
     * bridge so network waits and wallet synchronization never block Qt.
     */
    using RpcCallback = std::function<void(UniValue result, QString error)>;
    using RpcError = WalletAsync::RpcError;
    using DetailedRpcCallback = std::function<void(UniValue result, RpcError error)>;
    void executeRpcAsync(std::string command, UniValue params, RpcCallback callback);
    void executeRpcAsyncDetailed(std::string command, UniValue params, DetailedRpcCallback callback);
    void executeRpcAsyncDetailed(std::string command, UniValue params, DetailedRpcCallback callback,
                                 WalletAsync::TaskOptions options);
    WalletAsync::WorkQueue& asyncWorkQueue();

    /**
     * Build the DigiDollar transaction-history view away from Qt's event
     * thread. Unlike executeRpcAsync(), this local wallet query does not
     * depend on the RPC server being started. Requests from multiple DD views
     * are coalesced into one wallet scan so tab changes do not multiply the
     * expensive ownership and confirmation reconstruction.
     */
    void getDigiDollarTransactionHistoryAsync(int count, int skip, RpcCallback callback);

    /** GUI-thread observation only. Scans in another wallet on this node can
     * also contend for chain locks. This is not transaction authorization. */
    bool digiDollarHistoryRefreshInProgress() const;
    QString digiDollarHistoryRefreshError() const { return m_digi_dollar_history_error; }

    /** Read stored DD receive requests without waiting for cs_wallet on Qt's
     * event thread. The shared wallet interface remains alive until the read
     * finishes; the callback runs on this model's thread. */
    using ReceiveRequestsCallback = std::function<void(std::vector<std::string> requests, QString error)>;
    void getDigiDollarReceiveRequestsAsync(ReceiveRequestsCallback callback);

    /**
     * Return the latest model-owned history snapshot without waiting for
     * cs_wallet. At startup this contains up to 50 persisted rows; a completed
     * asynchronous refresh replaces it with the authoritative history.
     */
    UniValue getCachedDigiDollarTransactionHistory(int count, int skip);

    // Generate new DigiDollar receiving address
    QString getNewDigiDollarAddress(const QString& label = "");

    // Get DigiDollarWallet for coin control
    DigiDollarWallet* getDigiDollarWallet() const;

    // WalletFrame keeps a separate, live view for each loaded wallet.
    bool isWalletViewSelected() const { return m_view_selected; }
    void setWalletViewSelected(bool selected)
    {
        if (m_view_selected == selected) return;
        m_view_selected = selected;
        Q_EMIT walletViewSelectionChanged(selected);
    }

private:
    bool m_view_selected{true};
    // Bounded Qt jobs retain the interface while reading snapshots or releasing
    // temporary signing authority, even if this model closes first. The public
    // constructor still accepts unique ownership.
    std::shared_ptr<interfaces::Wallet> m_wallet;
    std::unique_ptr<interfaces::Handler> m_handler_unload;
    std::unique_ptr<interfaces::Handler> m_handler_status_changed;
    std::unique_ptr<interfaces::Handler> m_handler_address_book_changed;
    std::unique_ptr<interfaces::Handler> m_handler_transaction_changed;
    std::unique_ptr<interfaces::Handler> m_handler_show_progress;
    std::unique_ptr<interfaces::Handler> m_handler_watch_only_changed;
    std::unique_ptr<interfaces::Handler> m_handler_can_get_addrs_changed;
    ClientModel* m_client_model;
    interfaces::Node& m_node;

    bool fHaveWatchOnly;
    bool fForceCheckBalanceChanged{false};

    // Wallet has an options model for wallet-specific options
    // (transaction fee, for example)
    OptionsModel *optionsModel;

    AddressTableModel* addressTableModel{nullptr};
    TransactionTableModel* transactionTableModel{nullptr};
    RecentRequestsTableModel* recentRequestsTableModel{nullptr};

    // Cache some values to be able to detect changes
    interfaces::WalletBalances m_cached_balances;
    QElapsedTimer m_balance_refresh_timer;
    bool m_balance_refresh_in_flight{false};
    uint64_t m_balance_revision{0};
    EncryptionStatus cachedEncryptionStatus{Unencrypted};
    QTimer* timer;

    struct DigiDollarHistoryRequest {
        int count{0};
        int skip{0};
        RpcCallback callback;
    };

    // A WalletModel belongs to exactly one wallet, making it the natural
    // boundary for both the immediate persisted seed and the single-flight
    // canonical refresh. Widgets never share history across wallet models.
    UniValue m_digi_dollar_history_cache{UniValue::VARR};
    std::vector<DigiDollarHistoryRequest> m_digi_dollar_history_requests;
    bool m_digi_dollar_history_refresh_in_flight{false};
    QString m_digi_dollar_history_error;

    // Block hash denoting when the last balance update was done.
    uint256 m_cached_last_update_tip{};
    std::unique_ptr<WalletAsync::WorkQueue> m_async_work_queue;

    void subscribeToCoreSignals();
    void unsubscribeFromCoreSignals();
    void checkBalanceChanged(const interfaces::WalletBalances& new_balances);

Q_SIGNALS:
    void walletViewSelectionChanged(bool selected);
    /** Emitted for every model on the node when a canonical DD history read
     * starts or completes, including failure and completion after unload. */
    void digiDollarHistoryRefreshStateChanged();

    // Signal that balance in wallet changed
    void balanceChanged(const interfaces::WalletBalances& balances);

    //! Ordinary DGB display changed, including reservations without ownership changes.
    //! Kept separate so reserve-only changes do not trigger DD history reads.
    void dgbBalanceChanged(const interfaces::WalletBalances& balances);

    // Signal that DigiDollar wallet state changed and DD widgets should refresh.
    void digiDollarChanged();

    // Encryption status of wallet changed
    void encryptionStatusChanged();

    // Signal emitted when wallet needs to be unlocked
    // It is valid behaviour for listeners to keep the wallet locked after this signal;
    // this means that the unlocking failed or was cancelled.
    void requireUnlock();

    // Fired when a message should be reported to the user
    void message(const QString &title, const QString &message, unsigned int style);

    // Coins sent: from wallet, to recipient, in (serialized) transaction:
    void coinsSent(WalletModel* wallet, SendCoinsRecipient recipient, QByteArray transaction);

    // Show progress dialog e.g. for rescan
    void showProgress(const QString &title, int nProgress);

    // Watch-only address added
    void notifyWatchonlyChanged(bool fHaveWatchonly);

    // Signal that wallet is about to be removed
    void unload();

    // Notify that there are now keys in the keypool
    void canGetAddressesChanged();

    void timerTimeout();

public Q_SLOTS:
    /* Starts a timer to periodically update the balance */
    void startPollBalance();

    /* Wallet status might have changed */
    void updateStatus();
    /* New transaction, or transaction changed status */
    void updateTransaction();
    /* New, updated or removed address book entry */
    void updateAddressBook(const QString &address, const QString &label, bool isMine, wallet::AddressPurpose purpose, int status);
    /* Watch-only added */
    void updateWatchOnlyFlag(bool fHaveWatchonly);
    /* Current, immature or unconfirmed balance might have changed - emit 'balanceChanged' if so */
    void pollBalanceChanged();
};

#endif // DIGIBYTE_QT_WALLETMODEL_H
