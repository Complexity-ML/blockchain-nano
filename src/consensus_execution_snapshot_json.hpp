#pragma once
#include "nano/core.hpp"
namespace nano::snapshot_detail {
// Existing authenticated checkpoint formats contain these historical display
// fields. Keep their bytes stable when RPC presentation evolves.
inline Json execution_block_json(const Block& block) {
  auto out = block.to_json(true);
  size_t historical_size = 500;
  for (size_t i = 0; i < block.transactions.size(); ++i) {
    const auto& tx = block.transactions[i];
    const auto size = tx.raw().size();
    if (size > SIZE_MAX - historical_size)
      throw std::overflow_error("checkpoint block size overflow");
    historical_size += size;
    if (tx.tx.type >= 2)
      out["transactions"][i].erase("gasPrice");
  }
  out["size"] = quantity(Int(historical_size));
  if (block.withdrawals.empty())
    out.erase("withdrawals");
  return out;
}
} // namespace nano::snapshot_detail
