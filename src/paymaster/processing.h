// Copyright (c) 2026 The DigiByte Core developers
// Distributed under the MIT software license, see COPYING.

#ifndef DIGIBYTE_PAYMASTER_PROCESSING_H
#define DIGIBYTE_PAYMASTER_PROCESSING_H

#include <initializer_list>
#include <optional>
#include <string_view>

namespace DigiDollar::Paymaster {
enum class ProviderProcessingDisposition { NO_MESSAGE, PROCESSED, REJECTED, DEFERRED };

struct ProviderProcessingFields {
    std::string_view name;
    bool processed;
    bool rejected;
    bool deferred;
};

constexpr ProviderProcessingFields DescribeProviderProcessing(ProviderProcessingDisposition disposition)
{
    using D = ProviderProcessingDisposition;
    switch (disposition) {
    case D::NO_MESSAGE: return {"no_message", false, false, false};
    case D::PROCESSED: return {"processed", true, false, false};
    case D::REJECTED: return {"rejected", true, true, false};
    case D::DEFERRED: return {"deferred", true, false, true};
    }
    return {"unknown", false, false, false};
}

/** Decode the canonical result or a legacy flags-only reply. Every reported
 * field must agree, including delivery if a response was actually queued. */
inline std::optional<ProviderProcessingDisposition> ReadProviderProcessingDisposition(
    std::optional<std::string_view> name, bool processed, bool rejected, bool deferred, bool queued)
{
    using D = ProviderProcessingDisposition;
    for (const auto disposition : {D::NO_MESSAGE, D::PROCESSED, D::REJECTED, D::DEFERRED}) {
        const auto fields = DescribeProviderProcessing(disposition);
        if ((!name || *name == fields.name) && processed == fields.processed &&
            rejected == fields.rejected && deferred == fields.deferred && (!queued || disposition == D::PROCESSED)) {
            return disposition;
        }
    }
    return std::nullopt;
}
} // namespace DigiDollar::Paymaster

#endif // DIGIBYTE_PAYMASTER_PROCESSING_H
