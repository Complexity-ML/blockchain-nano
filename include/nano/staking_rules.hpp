#pragma once
#include <cstdint>
#include <stdexcept>
namespace nano {
struct StakingQueryLimits {
  uint64_t per_call_gas = 5000000;
  uint64_t sync_gas = 50000000;
  uint64_t page_size = 0; // Zero selects the historical full-list interface.
  // Version 3: registry bound shared with NanoStaking.MAX_VALIDATORS. Zero: unbounded (versions 1-2).
  uint64_t max_validators = 0;
  void validate() const {
    if (!per_call_gas || sync_gas < per_call_gas)
      throw std::invalid_argument("invalid staking query gas limits");
    if (max_validators && (!page_size || page_size > max_validators))
      throw std::invalid_argument("registry bound requires a page size within the bound");
  }
};
} // namespace nano
