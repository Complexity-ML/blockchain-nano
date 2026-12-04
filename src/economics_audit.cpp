#include "nano/economics_audit.hpp"
#include "nano/chain.hpp"
#include "nano/evm.hpp"
#include <fstream>
#include <iostream>
namespace nano {
namespace {
Json load_json(const std::string& path) {
  std::ifstream input(path);
  if (!input)
    throw std::runtime_error("cannot open " + path);
  Json data;
  input >> data;
  return data;
}
Int total_supply(const State& state) {
  Int total = 0;
  for (const auto& [who, account] : state.accounts_view())
    total += account.balance;
  return total;
}
Bytes selector(const std::string& signature) {
  auto h = keccak(Bytes(signature.begin(), signature.end()));
  h.resize(4);
  return h;
}
} // namespace
// nano economics-audit <genesis.json> <database> [from] [to]
// Equations checked for every block n (Paris/Shanghai rules, consensus "pos" BFT: no uncles):
//   supply(n) = supply(n-1) + 2 NANO - baseFee(n) * gasUsed(n)
//   balance(staking) = sum(deposit amounts) + forfeitedStake
//   active consensus registry = active contract entries (same addresses, stake = deposit)
int economics_audit_command(int argc, char** argv) {
  if (argc < 4 || argc > 6)
    throw std::invalid_argument("economics-audit requires genesis.json database [from] [to]");
  auto genesis = Genesis::from_json(load_json(argv[2]));
  if (genesis.evm_revision != EvmRevision::Paris && genesis.evm_revision != EvmRevision::Shanghai)
    throw std::invalid_argument("economics-audit covers the Paris/Shanghai fee rules only");
  // The equations below are those of the BFT proof-of-stake profile: beacon
  // chains pay no execution reward and PoW chains may reward uncles.
  if (genesis.consensus != "pos")
    throw std::invalid_argument("economics-audit covers the BFT proof-of-stake profile (consensus \"pos\") only");
  Blockchain chain(argv[3], genesis, ChainStore::OpenMode::ReadOnly);
  const auto& store = chain.store();
  Int tip = chain.tip().header.number;
  Int from = argc >= 5 ? quantity(Json(std::string(argv[4]))) : Int(1);
  Int to = argc == 6 ? quantity(Json(std::string(argv[5]))) : tip;
  if (from < 1 || to > tip || from > to)
    throw std::invalid_argument("invalid block range");
  const Int reward("2000000000000000000");
  Int issued = 0, burned = 0, skipped = 0;
  Json violations = Json::array();
  auto violation = [&](const Int& n, const std::string& rule, Json detail) {
    if (violations.size() < 50)
      violations.push_back({{"block", quantity(n)}, {"rule", rule}, {"detail", detail}});
  };
  auto previous = store.state_at(from - 1);
  for (Int n = from; n <= to; ++n) {
    auto state = store.state_at(n);
    auto block = store.block_by_number(n);
    if (!state || !block || !previous) {
      ++skipped;
      previous = std::move(state);
      continue;
    }
    const auto& header = block->header;
    Int fee_burn = header.base_fee.value_or(Int(0)) * header.gas_used;
    if (!block->uncles.empty())
      violation(n, "no uncles under BFT", block->uncles.size());
    Int expected = total_supply(*previous) + reward - fee_burn, actual = total_supply(*state);
    if (expected != actual)
      violation(n, "supply",
                {{"expected", expected.get_str()},
                 {"actual", actual.get_str()},
                 {"difference", Int(actual - expected).get_str()}});
    issued += reward;
    burned += fee_burn;
    if (!genesis.staking_contract.empty() && !state->get(address(genesis.staking_contract)).code.empty()) {
      auto target = address(genesis.staking_contract);
      auto call = [&](const Bytes& data) {
        ExecutionContext ctx;
        ctx.revision = genesis.evm_revision;
        ctx.address = target;
        ctx.code = state->get(target).code;
        ctx.data = data;
        ctx.is_static = true;
        ctx.gas = 200000000;
        ctx.chain_id = genesis.chain_id;
        ctx.number = header.number;
        ctx.timestamp = header.timestamp;
        ctx.block_hash = [&](const Int& k) {
          auto b = store.block_by_number(k);
          if (!b)
            throw std::runtime_error("missing ancestor");
          return b->header.hash();
        };
        auto result = EVM(*state).execute(ctx);
        if (!result.success)
          throw std::runtime_error("staking view call failed at block " + n.get_str());
        return result.return_data;
      };
      auto count = u64(integer(call(selector("getValidatorCount()"))));
      Int deposits = 0;
      std::map<std::string, std::pair<Int, bool>> entries;
      for (uint64_t start = 0; start < count; start += 100) {
        auto k = std::min<uint64_t>(100, count - start);
        auto page = call(concat(selector("getValidatorEntries(uint256,uint256)"),
                                concat(bytes(Int(std::to_string(start)), 32), bytes(Int(std::to_string(k)), 32))));
        for (uint64_t i = 0; i < k; ++i) {
          auto at = [&](size_t o) {
            return integer(Bytes(page.begin() + 64 + i * 96 + o, page.begin() + 96 + i * 96 + o));
          };
          entries[address(hex(bytes(at(0), 20)))] = {at(32), at(64) == 1};
          deposits += at(32);
        }
      }
      Int forfeited = integer(call(selector("forfeitedStake()")));
      Int balance = state->get(target).balance;
      if (balance != deposits + forfeited)
        violation(
            n, "staking balance = deposits + forfeitedStake",
            {{"balance", balance.get_str()}, {"deposits", deposits.get_str()}, {"forfeited", forfeited.get_str()}});
      // The registry must mirror the contract exactly (sync_staking_contract):
      // compare the active sets in both directions.
      auto registry = store.consensus_at(n);
      if (!registry)
        violation(n, "consensus registry stored once the staking contract exists", nullptr);
      else {
        std::map<std::string, Int> registered;
        for (const auto& member : ProofOfStake::from_json(*registry).validators())
          if (member.value("is_active", false))
            registered[address(member.at("address").get<std::string>())] = quantity(member.at("stake"));
        for (const auto& [who, entry] : entries) {
          bool active = entry.second && entry.first >= ProofOfStake::minimum_stake;
          auto found = registered.find(who);
          if (active && (found == registered.end() || found->second != entry.first))
            violation(n, "consensus stake = contract deposit", {{"validator", who}});
        }
        for (const auto& [who, stake] : registered) {
          auto entry = entries.find(who);
          if (entry == entries.end() || !entry->second.second || entry->second.first < ProofOfStake::minimum_stake)
            violation(n, "consensus validator is active in the contract", {{"validator", who}});
        }
      }
    }
    previous = std::move(state);
  }
  Json result = {{"ok", violations.empty()},
                 {"from", quantity(from)},
                 {"to", quantity(to)},
                 {"skippedWithoutState", skipped.get_str()},
                 {"issuedWei", issued.get_str()},
                 {"baseFeeBurnedWei", burned.get_str()},
                 {"violations", violations}};
  std::cout << result.dump(2) << "\n";
  return violations.empty() ? 0 : 1;
}
} // namespace nano
