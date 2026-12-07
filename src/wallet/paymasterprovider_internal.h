// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef DIGIBYTE_WALLET_PAYMASTERPROVIDER_INTERNAL_H
#define DIGIBYTE_WALLET_PAYMASTERPROVIDER_INTERNAL_H

#include <streams.h>
#include <version.h>

#include <vector>

namespace wallet::paymaster_provider {

template <typename T>
std::vector<unsigned char> CanonicalBytes(const T& object)
{
    CDataStream stream{SER_NETWORK, ::PROTOCOL_VERSION};
    stream << object;
    const auto bytes = MakeUCharSpan(stream);
    return {bytes.begin(), bytes.end()};
}

} // namespace wallet::paymaster_provider

#endif // DIGIBYTE_WALLET_PAYMASTERPROVIDER_INTERNAL_H
