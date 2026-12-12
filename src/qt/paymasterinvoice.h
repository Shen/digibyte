// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef DIGIBYTE_QT_PAYMASTERINVOICE_H
#define DIGIBYTE_QT_PAYMASTERINVOICE_H

#include <base58.h>
#include <paymaster/sponsorship.h>
#include <qt/paymentlink.h>

#include <QString>

namespace PaymasterQt {
inline bool IsInvoiceAddress(const std::string& address)
{
    return CDigiDollarAddress{address}.IsValidForCurrentNetwork();
}

inline std::optional<DigiDollar::Paymaster::DigiDollarInvoiceURI> ParseInvoiceLink(const QString& uri)
{
    std::string error;
    if (!PaymentLinks::IsDigiDollar(uri)) return std::nullopt;
    const QString canonical = QStringLiteral("digidollar:") + uri.mid(DigiDollar::PAYMENT_SCHEME.size());
    return DigiDollar::Paymaster::ParseDigiDollarInvoiceURI(canonical.toStdString(), IsInvoiceAddress, error);
}

inline QString FormatInvoiceLink(const DigiDollar::Paymaster::DigiDollarInvoiceURI& invoice)
{
    std::string error;
    const auto uri = DigiDollar::Paymaster::FormatDigiDollarInvoiceURI(invoice, IsInvoiceAddress, error);
    return uri ? QString::fromStdString(*uri) : QString{};
}
} // namespace PaymasterQt

#endif // DIGIBYTE_QT_PAYMASTERINVOICE_H
