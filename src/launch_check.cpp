#include "nano/launch_check.hpp"
#include "nano/chain.hpp"
#include "nano/client.hpp"
#include <algorithm>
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
Bytes selector(const std::string& signature) {
  auto h = keccak(Bytes(signature.begin(), signature.end()));
  h.resize(4);
  return h;
}
} // namespace
// nano launch-check <URL> <genesis.json> <NanoStaking.json>
// Read-only: compares the live node and its staking contract with the local
// genesis and contract artifact, then reports the effective voting weight.
int launch_check_command(int argc, char** argv) {
  if (argc != 5)
    throw std::invalid_argument("launch-check requires URL genesis.json NanoStaking.json");
  auto genesis = Genesis::from_json(load_json(argv[3]));
  auto artifact = load_json(argv[4]);
  RpcClient client({argv[2]}, std::chrono::seconds(10), 1);
  Json checks = Json::array();
  bool ok = true;
  auto check = [&](const std::string& name, bool passed, Json detail = nullptr) {
    checks.push_back({{"check", name}, {"ok", passed}, {"detail", detail}});
    ok = ok && passed;
    return passed;
  };
  auto status = client.call("nano_networkStatus");
  check("chain identity",
        quantity(Json(status.at("chain_id").dump())) == genesis.chain_id &&
            unhex(status.at("genesis_hash").get<std::string>()) == genesis.block.header.hash(),
        {{"nodeGenesisHash", status.at("genesis_hash")}, {"localGenesisHash", hex(genesis.block.header.hash())}});
  auto peers = client.call("nno_getNodes");
  check("peers", peers.value("totalPeers", Json(0)).get<uint64_t>() > 0,
        {{"peers", peers.value("totalPeers", Json(0))}, {"bootnodes", peers.value("bootnodes", Json::array())}});
  if (!check("staking contract configured", !genesis.staking_contract.empty()))
    return std::cout << Json{{"ok", false}, {"checks", checks}}.dump(2) << "\n", 1;
  const auto target = address(genesis.staking_contract);
  // The deployer is a genesis account (bootstrap validator or an allocation);
  // the contract must sit at one of its first CREATE addresses.
  std::vector<std::string> candidates{genesis.bootstrap_validator};
  for (const auto& [who, account] : genesis.state.accounts_view())
    candidates.push_back(who);
  std::optional<uint64_t> nonce;
  std::string deployer;
  for (const auto& who : candidates)
    for (uint64_t n = 0; n < 64 && !nonce; ++n)
      if (!who.empty() && address(create_address(who, Int(std::to_string(n)))) == target) {
        nonce = n;
        deployer = address(who);
      }
  check("staking address derives from a genesis account", nonce.has_value(),
        {{"stakingContract", target},
         {"deployer", deployer.empty() ? Json(nullptr) : Json(deployer)},
         {"deploymentNonce", nonce ? Json(*nonce) : Json(nullptr)}});
  auto code = client.call("eth_getCode", {target, "latest"}).get<std::string>();
  auto expected = artifact.at("deployedBytecode").get<std::string>();
  if (expected.rfind("0x", 0) != 0)
    expected = "0x" + expected;
  if (!check("staking bytecode matches artifact", unhex(code) == unhex(expected),
             {{"deployedBytes", unhex(code).size()}, {"artifactBytes", unhex(expected).size()}}))
    return std::cout << Json{{"ok", false}, {"checks", checks}}.dump(2) << "\n", 1;
  auto view = [&](const Bytes& data) {
    return unhex(client.call("eth_call", {Json{{"to", target}, {"data", hex(data)}}, "latest"}).get<std::string>());
  };
  check("contract bound to this chain", view(selector("genesisHash()")) == genesis.block.header.hash() &&
                                            integer(view(selector("chainId()"))) == genesis.chain_id);
  if (genesis.staking_query_limits.max_validators)
    check("registry bound matches genesis",
          integer(view(selector("MAX_VALIDATORS()"))) ==
              Int(std::to_string(genesis.staking_query_limits.max_validators)),
          {{"genesisMaxValidators", genesis.staking_query_limits.max_validators}});
  else
    check("registry bound in genesis", false, "stakingQueryRules version 3 (maxValidators) is not set");
  // Effective registry: node view versus contract entries.
  auto count = u64(integer(view(selector("getValidatorCount()"))));
  std::map<std::string, std::pair<Int, bool>> contract;
  for (uint64_t start = 0; start < count; start += 100) {
    auto n = std::min<uint64_t>(100, count - start);
    auto page = view(concat(selector("getValidatorEntries(uint256,uint256)"),
                            concat(bytes(Int(std::to_string(start)), 32), bytes(Int(std::to_string(n)), 32))));
    for (uint64_t i = 0; i < n; ++i) {
      auto at = [&](size_t offset) {
        return integer(Bytes(page.begin() + 64 + i * 96 + offset, page.begin() + 96 + i * 96 + offset));
      };
      contract[address(hex(bytes(at(0), 20)))] = {at(32), at(64) == 1};
    }
  }
  auto node = client.call("nno_getValidators");
  std::map<std::string, Int> active;
  Int total = 0;
  for (const auto& member : node)
    if (member.value("is_active", false)) {
      auto who = address(member.at("address").get<std::string>());
      active[who] = quantity(member.at("stake"));
      total += active[who];
    }
  bool same = true;
  for (const auto& [who, entry] : contract)
    if (entry.second && entry.first >= Int("10000000000000000000000") &&
        (!active.contains(who) || active[who] != entry.first))
      same = false;
  for (const auto& [who, stake] : active)
    if (!contract.contains(who) || contract[who].first != stake)
      same = false;
  check("node registry equals contract", same, {{"contractEntries", count}, {"nodeActive", active.size()}});
  std::vector<std::pair<Int, std::string>> weights;
  for (const auto& [who, stake] : active)
    weights.emplace_back(stake, who);
  std::sort(weights.rbegin(), weights.rend());
  Json distribution = Json::array();
  Int running = 0;
  size_t third = 0, two_thirds = 0;
  for (size_t i = 0; i < weights.size(); ++i) {
    running += weights[i].first;
    if (!third && running * 3 > total)
      third = i + 1;
    if (!two_thirds && running * 3 > total * 2)
      two_thirds = i + 1;
    if (i < 10)
      distribution.push_back(
          {{"validator", weights[i].second},
           {"stake", weights[i].first.get_str()},
           {"share", total > 0 ? double(Int(weights[i].first * 10000 / total).get_si()) / 100.0 : 0.0}});
  }
  // BFT needs more than 2/3 of stake: if one validator holds over 1/3, it alone can halt the chain.
  check("no single validator can block finality", third > 1,
        {{"validatorsToExceedOneThird", third}, {"validatorsToExceedTwoThirds", two_thirds}});
  std::cout << Json{{"ok", ok},
                    {"checks", checks},
                    {"activeValidators", active.size()},
                    {"totalActiveStakeWei", total.get_str()},
                    {"largestWeights", distribution}}
                   .dump(2)
            << "\n";
  return ok ? 0 : 1;
}
} // namespace nano
