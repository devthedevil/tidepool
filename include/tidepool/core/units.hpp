// SPDX-License-Identifier: MIT
// Conversions between on-chain integer amounts and human units. The AMM core is
// exact integer math; strategy and analytics code works in doubles (ETH, USDC).
#pragma once

#include <cmath>

#include "tidepool/core/u256.hpp"

namespace tidepool {

inline double to_human(const U256& raw, int decimals) {
    return static_cast<double>(raw.to_long_double() / std::pow(10.0L, decimals));
}

inline U256 to_raw(double human, int decimals) {
    if (!(human > 0.0)) return U256{};
    return U256::from_long_double(static_cast<long double>(human) * std::pow(10.0L, decimals));
}

inline constexpr double kBps = 1e-4;

}  // namespace tidepool
