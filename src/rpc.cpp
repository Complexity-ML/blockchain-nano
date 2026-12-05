#include "nano/rpc_timing.hpp"
#include "nano/rpc.hpp"
#include "nano/trie_proof.hpp"
#include "../network/altair_rpc_service.hpp"
#include "../network/bellatrix_rpc_service.hpp"
#include "nano/consensus_capella_runtime.hpp"
#include "../network/capella_consensus_service.hpp"
#include "../network/capella_inventory_sessions.hpp"
#include <openssl/crypto.h>
namespace nano {
namespace {
Json error_response(const Json& id, int code, const std::string& message, const Json& data = nullptr) {
  Json error = {{"code", code}, {"message", message}};
  if (!data.is_null())
    error["data"] = data;
  return {{"jsonrpc", "2.0"}, {"id", id}, {"error", error}};
}
void arity(const Json& p, size_t min, size_t max) {
  if (p.size() < min || p.size() > max)
    throw RpcError(-32602, "Invalid parameter count");
}
// Constant-time bearer token check for the private network channel.
bool token_matches(const std::string& expected, const Json& value) {
  if (expected.empty() || !value.is_string())
    return false;
  const auto& given = value.get_ref<const std::string&>();
  return given.size() == expected.size() && CRYPTO_memcmp(given.data(), expected.data(), expected.size()) == 0;
}
Bytes hash_arg(const Json& j) {
  auto value = unhex(j.get<std::string>());
  if (value.size() != 32)
    throw RpcError(-32602, "Expected 32-byte hash");
  return value;
}
// Reject an envelope for another chain before spending local signature-work
// capacity. Inspect at most fourteen top-level field headers, without copying
// or recursively parsing nested payloads. This never admits a transaction:
// canonical nested data and the signature are checked after budget admission.
Int envelope_chain_id(const Bytes& input) {
  if (input.empty())
    throw std::invalid_argument("invalid transaction size");
  struct Field {
    bool list;
    size_t begin, end;
  };
  auto field = [&](size_t& position, size_t limit) -> Field {
    if (position >= limit)
      throw std::invalid_argument("invalid RLP nesting/length");
    const auto begin = position;
    const uint8_t tag = input[position++];
    if (tag < 128)
      return {false, begin, position};
    const bool list = tag >= 192;
    size_t length = 0;
    if (tag < 184)
      length = tag - 128;
    else if (tag >= 192 && tag < 248)
      length = tag - 192;
    else {
      const size_t width = tag < 192 ? tag - 183 : tag - 247;
      if (width > sizeof(size_t) || width > limit - position || input[position] == 0)
        throw std::invalid_argument("bad RLP length");
      for (size_t i = 0; i < width; ++i)
        length = (length << 8) | input[position++];
      if (length < 56)
        throw std::invalid_argument("noncanonical RLP");
    }
    if (length > limit - position)
      throw std::invalid_argument("truncated RLP");
    if (!list && length == 1 && input[position] < 128)
      throw std::invalid_argument("noncanonical RLP byte");
    const auto payload = position;
    position += length;
    return {list, payload, position};
  };
  unsigned type = 0;
  size_t position = 0;
  if (input[0] < 128) {
    type = input[0];
    if (type < 1 || type > 4)
      throw std::invalid_argument("unsupported transaction type");
    ++position;
  }
  const auto root = field(position, input.size());
  if (!root.list || position != input.size())
    throw std::invalid_argument("invalid transaction fields");
  const size_t expected = type == 0 ? 9 : type == 1 ? 11 : type == 2 ? 12 : type == 3 ? 14 : 13;
  position = root.begin;
  Int chain_value;
  for (size_t i = 0; i < expected; ++i) {
    const auto item = field(position, root.end);
    if (i == (type ? 0u : 6u)) {
      if (item.list || item.end - item.begin > 32 || (item.end > item.begin && input[item.begin] == 0))
        throw std::invalid_argument("noncanonical RLP integer");
      chain_value = integer(Bytes(input.begin() + item.begin, input.begin() + item.end));
    }
  }
  if (position != root.end)
    throw std::invalid_argument("invalid transaction fields");
  if (type)
    return chain_value;
  const auto& v = chain_value;
  if (v == 27 || v == 28)
    return 0;
  if (v < 35)
    throw std::invalid_argument("invalid legacy v");
  return Int((v - 35) / 2);
}
Json tx_json(const SignedTransaction& tx, const Block* block = nullptr, size_t index = 0) {
  auto result = tx.to_json();
  if (tx.tx.type >= 2)
    result["gasPrice"] =
        quantity(block ? tx.tx.effective_gas_price(block->header.base_fee.value_or(Int(0))) : tx.tx.max_fee);
  result["blockHash"] = block ? Json(hex(block->header.hash())) : Json(nullptr);
  result["blockNumber"] = block ? Json(quantity(block->header.number)) : Json(nullptr);
  result["transactionIndex"] = block ? Json(quantity(Int(index))) : Json(nullptr);
  return result;
}
Json block_json(const Block& b, bool full) {
  auto result = b.to_json(full);
  if (full)
    for (size_t i = 0; i < b.transactions.size(); ++i)
      result["transactions"][i] = tx_json(b.transactions[i], &b, i);
  return result;
}
Transaction simulation_transaction(Json call) {
  // Nullable RPC fee fields are absent, not transaction-type selectors.
  for (const auto* name : {"gasPrice", "maxFeePerGas", "maxPriorityFeePerGas"})
    if (call.contains(name) && call[name].is_null())
      call.erase(name);
  // Geth/Anvil simulations prefer input (including empty input) over data.
  for (const auto* name : {"data", "input"})
    if (call.contains(name)) {
      if (call[name].is_null())
        call.erase(name);
      else
        (void)unhex(call[name].get<std::string>());
    }
  if (call.contains("input"))
    call["data"] = call["input"];
  auto tx = Transaction::from_json(call);
  if (tx.type < 2 && !call.contains("gasPrice"))
    tx.gas_price = 0;
  return tx;
}
ExecutionResult simulate(const State& state, const Header& header, const Int& chain_id, const Json& call, uint64_t gas,
                         const std::map<Int, Bytes>& ancestors, EvmRevision revision,
                         const std::function<void()>& checkpoint, EvmAccessListTrace* trace = nullptr) {
  checkpoint();
  State copy = state;
  const auto tx = simulation_transaction(call);
  const auto sender = address(call.value("from", std::string("0x0000000000000000000000000000000000000000")));
  const auto& account = state.get(sender);
  const Int intrinsic = transaction_intrinsic_gas(tx, revision), floor = transaction_floor_gas(tx, revision),
            gas_int(std::to_string(gas));
  if (gas_int < intrinsic || gas_int < floor) {
    if (trace)
      throw RpcError(-32000, "Intrinsic gas exceeds access list simulation limit");
    ExecutionResult out;
    out.error = gas_int < intrinsic ? "intrinsic gas exceeds limit" : "transaction gas below calldata floor";
    return out;
  }
  // Keep the historical pre-London access-list base at zero. Normal calls on
  // NanoExperimental retain their existing explicit dynamic GASPRICE calculation.
  const Int base = trace && revision < EvmRevision::Paris ? Int(0) : header.base_fee.value_or(Int(0));
  // RPC messages select their fee style from the supplied fee fields, not the
  // signed-envelope type hint. Omitted fees stay zero; no wallet tip is invented.
  const Int cap = call.contains("gasPrice") ? tx.gas_price : tx.max_fee;
  const Int price = call.contains("gasPrice") ? tx.gas_price : std::min(cap, Int(base + tx.priority_fee));
  if (revision >= EvmRevision::Paris && cap < base && (cap != 0 || tx.priority_fee != 0))
    throw RpcError(-32000, "Fee cap below selected block base fee");
  const Int required = tx.value + gas_int * cap;
  if (required >= (Int(1) << 256) || account.balance < required)
    throw RpcError(-32000, "Insufficient funds for gas and value");
  if (account.nonce >= Int("18446744073709551615"))
    throw RpcError(-32000, "Sender nonce exceeds simulation limit");
  const auto destination = tx.to ? address(*tx.to) : create_address(sender, account.nonce);
  if (!tx.to && (state.get(destination).nonce != 0 || !state.get(destination).code.empty() ||
                 (revision != EvmRevision::NanoExperimental && !state.get(destination).storage.empty()))) {
    ExecutionResult out;
    out.error = "contract address collision";
    out.gas_used = gas;
    return out;
  }
  // Gas purchase and nonce advancement are visible to this execution only.
  // CREATE uses the captured state nonce, never the untrusted RPC nonce hint.
  copy.get(sender).balance -= gas_int * price;
  copy.get(sender).nonce = account.nonce + 1;
  if (!copy.transfer(sender, destination, tx.value))
    throw RpcError(-32000, "Insufficient funds for call value");
  ExecutionContext ctx;
  ctx.checkpoint = checkpoint;
  ctx.revision = revision;
  ctx.access_list = tx.access_list;
  ctx.origin = sender;
  ctx.caller = sender;
  ctx.address = destination;
  ctx.value = tx.value;
  ctx.gas = gas - u64(intrinsic);
  ctx.chain_id = chain_id;
  ctx.gas_price = price;
  ctx.coinbase = header.coinbase;
  ctx.timestamp = header.timestamp;
  ctx.number = header.number;
  ctx.prevrandao = block_randomness(header, revision);
  ctx.gas_limit = header.gas_limit;
  ctx.base_fee = price == 0 ? Int(0) : base;
  if (revision >= EvmRevision::Cancun)
    ctx.blob_base_fee = blob_base_fee(header.excess_blob_gas.value_or(Int(0)), revision);
  ctx.block_hash = [&ancestors](const Int& number) {
    auto it = ancestors.find(number);
    if (it == ancestors.end())
      throw std::runtime_error("missing ancestor block");
    return it->second;
  };
  if (tx.to) {
    ctx.data = tx.data;
    ctx.code = copy.get(destination).code;
  } else {
    ctx.code = tx.data;
    ctx.contract_creation = true;
    copy.get(destination).nonce = 1;
  }
  if (revision >= EvmRevision::Prague && tx.to)
    if (auto target = delegation_target(ctx.code)) {
      ctx.authorization_warm_addresses.insert(*target);
      ctx.code = is_precompile(integer(unhex(*target)), revision) ? Bytes{}
                                                                  : static_cast<const State&>(copy).get(*target).code;
    }
  EVM evm(copy);
  auto result = trace ? evm.execute(ctx, *trace) : evm.execute(ctx);
  if (result.success && !tx.to) {
    const uint64_t deposit = result.return_data.size() * 200;
    if (result.return_data.size() > 24576 || deposit > ctx.gas - result.gas_used ||
        ((revision >= EvmRevision::Paris) && !result.return_data.empty() && result.return_data[0] == 0xef)) {
      result.success = false;
      result.error = "contract code deposit out of gas";
      if (trace) {
        result.gas_used = ctx.gas;
        result.gas_refund = 0;
      }
    } else
      result.gas_used += deposit;
  }
  // Access-list results quote gas after refunds. The estimator still needs its
  // original pre-refund allowance hint and verifies every candidate by execution.
  Int consumed = intrinsic + Int(std::to_string(result.gas_used));
  if (trace && result.success)
    consumed -=
        std::max(Int(0), std::min(result.gas_refund, Int(consumed / (revision == EvmRevision::Berlin ? 2 : 5))));
  result.gas_used = u64(std::max(consumed, floor));
  if (trace)
    checkpoint();
  return result;
}

Int access_quantity(const Json& value, unsigned width, const char* name) {
  if (!value.is_string())
    throw RpcError(-32602, std::string("Expected quantity: ") + name);
  const auto& text = value.get_ref<const std::string&>();
  if (text.size() < 3 || text.size() > 2 + (width + 3) / 4 || !text.starts_with("0x"))
    throw RpcError(-32602, std::string("Invalid quantity: ") + name);
  const auto n = quantity(value);
  if (n < 0 || n >= (Int(1) << width) || quantity(n) != text)
    throw RpcError(-32602, std::string("Invalid quantity: ") + name);
  return n;
}
bool access_prefix(const std::string& s) {
  return s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
}
std::string access_address(const Json& value) {
  if (!value.is_string())
    throw RpcError(-32602, "Expected 20-byte address");
  const auto& text = value.get_ref<const std::string&>();
  if (text.size() != 42 || !access_prefix(text))
    throw RpcError(-32602, "Expected 20-byte address");
  return address(text);
}
void access_data(const Json& value) {
  if (!value.is_string())
    throw RpcError(-32602, "Expected hex data");
  const auto& text = value.get_ref<const std::string&>();
  if (!access_prefix(text) || text.size() % 2)
    throw RpcError(-32602, "Invalid hex data");
  (void)unhex(text);
}
// Shared object validation; legacy DATA strings remain an access-list extension.
struct SimulationBlockSelector {
  Json tag;
  bool hash_selected = false, canonical_required = false, object = false;
  Bytes hash;
};
SimulationBlockSelector simulation_block_selector(Json tag, bool legacy_hash_string) {
  SimulationBlockSelector out;
  out.object = tag.is_object();
  if (out.object) {
    for (auto it = tag.begin(); it != tag.end(); ++it)
      if (it.key() != "blockNumber" && it.key() != "blockHash" && it.key() != "requireCanonical")
        throw RpcError(-32602, "Invalid block selector field");
    const bool number = tag.contains("blockNumber"), hash = tag.contains("blockHash");
    if (number == hash)
      throw RpcError(-32602, "Specify one block number or block hash");
    if (tag.contains("requireCanonical")) {
      if (!hash || !tag["requireCanonical"].is_boolean())
        throw RpcError(-32602, "requireCanonical requires blockHash and boolean");
      out.canonical_required = tag["requireCanonical"].get<bool>();
    }
    if (hash) {
      if (!tag["blockHash"].is_string() || tag["blockHash"].get_ref<const std::string&>().size() != 66 ||
          !access_prefix(tag["blockHash"].get_ref<const std::string&>()))
        throw RpcError(-32602, "Expected 32-byte block hash");
      out.hash = hash_arg(tag["blockHash"]);
      out.hash_selected = true;
    } else {
      (void)access_quantity(tag["blockNumber"], 64, "blockNumber");
      tag = Json(tag["blockNumber"]);
    }
  } else if (legacy_hash_string && tag.is_string() && tag.get_ref<const std::string&>().size() == 66) {
    out.hash = hash_arg(tag);
    out.hash_selected = true;
  }
  out.tag = std::move(tag);
  return out;
}
void require_simulation_canonical_header(const Header& selected, const std::optional<Block>& canonical,
                                         bool require_canonical) {
  const bool is_canonical = canonical && canonical->header.hash() == selected.hash();
  if (require_canonical && !is_canonical)
    throw RpcError(-32000, "Selected block is not canonical");
  // Historical states are keyed by canonical height, never fabricate branch state.
  if (!is_canonical)
    throw RpcError(-32000, "Selected block state is unavailable");
}
bool state_reader_method(const std::string& method) {
  return method == "eth_getBalance" || method == "eth_getCode" || method == "eth_getTransactionCount" ||
         method == "eth_getStorageAt";
}
Int proof_storage_key(const Json& value) {
  if (value.is_string()) {
    const auto& text = value.get_ref<const std::string&>();
    if (text.size() == 66 && access_prefix(text)) {
      const auto raw = unhex(text);
      if (raw.size() == 32)
        return integer(raw);
    }
  }
  return access_quantity(value, 256, "storage key");
}
void validate_proof_limits(const RpcStateReadLimits& p) {
  if (!p.maximum_storage_keys || p.maximum_storage_keys > 65536 || !p.maximum_accounts ||
      p.maximum_accounts > 1048576 || !p.maximum_storage_entries || p.maximum_storage_entries > 4194304 ||
      !p.maximum_snapshot_bytes || p.maximum_snapshot_bytes > 256 * 1024 * 1024 || !p.maximum_trie_bytes ||
      p.maximum_trie_bytes > 256 * 1024 * 1024 || !p.maximum_trie_nodes || p.maximum_trie_nodes > 12582913 ||
      !p.maximum_output_bytes || p.maximum_output_bytes > 16 * 1024 * 1024)
    throw std::invalid_argument("Invalid RPC proof limits");
}
struct CapturedAccountState {
  Account account;
  std::unique_ptr<MptProofTrie> accounts, storage;
};
CapturedAccountState decode_execution_state(const std::string& encoded, const Header& header,
                                            const std::string& requested, const RpcStateReadLimits& limits,
                                            const std::function<void()>& check) {
  // A bounded serialized value is decoded on the worker after both mutexes were
  // released. Parser events and every account/slot/trie visit share one deadline.
  Json decoded;
  try {
    decoded = Json::parse(encoded, [&](int depth, Json::parse_event_t, Json&) {
      check();
      if (depth > 8)
        throw RpcError(-32603, "Persisted state nesting invalid");
      return true;
    });
  } catch (const Json::exception&) {
    throw RpcError(-32603, "Persisted state JSON invalid");
  }
  if (!decoded.is_object())
    throw RpcError(-32603, "Persisted state must be an object");
  if (decoded.size() > limits.maximum_accounts)
    throw RpcError(-32005, "Proof account limit exceeded");
  size_t slots = 0, nodes = 0, trie_bytes = 0;
  std::map<Bytes, Bytes> accounts;
  std::unique_ptr<MptProofTrie> selected_storage;
  Account selected_account;
  const auto trie = [&](const std::map<Bytes, Bytes>& entries, size_t entry_limit) {
    check();
    if (nodes >= limits.maximum_trie_nodes || trie_bytes >= limits.maximum_trie_bytes)
      throw RpcError(-32005, "Proof trie work limit exceeded");
    MptProofLimits policy;
    policy.maximum_entries = entry_limit;
    policy.maximum_input_bytes = limits.maximum_snapshot_bytes;
    policy.maximum_nodes = limits.maximum_trie_nodes - nodes;
    policy.maximum_materialized_bytes = limits.maximum_trie_bytes - trie_bytes;
    policy.maximum_proof_bytes = limits.maximum_output_bytes;
    auto built = std::make_unique<MptProofTrie>(entries, policy, check);
    nodes += built->node_count();
    trie_bytes += built->materialized_bytes();
    return built;
  };
  for (auto it = decoded.begin(); it != decoded.end(); ++it) {
    check();
    const auto account = access_address(Json(it.key()));
    if (account != it.key())
      throw RpcError(-32603, "Persisted account address is not canonical");
    const auto& row = it.value();
    if (!row.is_object())
      throw RpcError(-32603, "Persisted account invalid");
    const auto nonce = quantity(row.value("nonce", Json("0x0"))), balance = quantity(row.value("balance", Json("0x0")));
    if (nonce < 0 || balance < 0)
      throw RpcError(-32603, "Persisted account integer invalid");
    const auto code = unhex(row.value("code", std::string("0x")));
    check();
    std::map<Bytes, Bytes> storage;
    if (row.contains("storage")) {
      if (!row["storage"].is_object())
        throw RpcError(-32603, "Persisted storage invalid");
      if (row["storage"].size() > limits.maximum_storage_entries - slots)
        throw RpcError(-32005, "Proof storage entry limit exceeded");
      slots += row["storage"].size();
      for (auto slot = row["storage"].begin(); slot != row["storage"].end(); ++slot) {
        check();
        const auto key = quantity(Json(slot.key())), value = quantity(slot.value());
        if (quantity(key) != slot.key())
          throw RpcError(-32603, "Persisted storage key is not canonical");
        const auto raw = bytes(key, 32);
        (void)bytes(value, 32);
        if (value != 0)
          storage.emplace(keccak(raw), Rlp(value).encode());
      }
    }
    // Match State::root exactly: storage alone does not persist an empty account.
    // Never return unauthenticated ghost storage from an omitted account.
    if (nonce == 0 && balance == 0 && code.empty())
      continue;
    auto built = trie(storage, limits.maximum_storage_entries);
    const auto account_value =
        Rlp(std::vector<Rlp>{Rlp(nonce), Rlp(balance), Rlp(built->root()), Rlp(keccak(code))}).encode();
    accounts.emplace(keccak(unhex(account)), account_value);
    if (account == requested) {
      selected_storage = std::move(built);
      selected_account.nonce = nonce;
      selected_account.balance = balance;
      selected_account.code = code;
      if (row.contains("storage"))
        for (auto slot = row["storage"].begin(); slot != row["storage"].end(); ++slot) {
          check();
          const auto value = quantity(slot.value());
          if (value != 0)
            selected_account.storage.emplace(quantity(Json(slot.key())), value);
        }
    }
  }
  check();
  auto account_trie = trie(accounts, limits.maximum_accounts);
  if (account_trie->root() != header.state_root)
    throw RpcError(-32000, "Selected block and state do not match");
  if (!selected_storage) {
    const std::map<Bytes, Bytes> empty;
    selected_storage = trie(empty, limits.maximum_storage_entries);
  }
  return {std::move(selected_account), std::move(account_trie), std::move(selected_storage)};
}
Json execution_state_proof(CapturedAccountState captured, const std::string& requested, const std::vector<Int>& keys,
                           const RpcStateReadLimits& limits, const std::function<void()>& check) {
  const auto& selected = captured.account;
  size_t output_bytes = 512;
  const auto charge = [&](size_t count) {
    if (count > limits.maximum_output_bytes - std::min(output_bytes, limits.maximum_output_bytes))
      throw RpcError(-32005, "Proof response byte limit exceeded");
    output_bytes += count;
  };
  const auto proof_json = [&](const std::vector<Bytes>& proof) {
    Json out = Json::array();
    for (const auto& raw : proof) {
      check();
      charge(raw.size() * 2 + 5);
      out.push_back(hex(raw));
    }
    return out;
  };
  Json out = {{"address", requested},
              {"balance", quantity(selected.balance)},
              {"nonce", quantity(selected.nonce)},
              {"codeHash", hex(keccak(selected.code))},
              {"storageHash", hex(captured.storage->root())},
              {"accountProof", proof_json(captured.accounts->proof(keccak(unhex(requested))))},
              {"storageProof", Json::array()}};
  for (const auto& key : keys) {
    check();
    const auto raw = bytes(key, 32);
    auto proof = captured.storage->proof(keccak(raw));
    Int value = 0;
    const auto found = selected.storage.find(key);
    if (found != selected.storage.end())
      value = found->second;
    charge(180);
    out["storageProof"].push_back({{"key", quantity(key)}, {"value", quantity(value)}, {"proof", proof_json(proof)}});
  }
  check();
  if (out.dump().size() > limits.maximum_output_bytes)
    throw RpcError(-32005, "Proof response byte limit exceeded");
  check();
  return out;
}
Json access_json(const std::vector<Access>& list, const std::function<void()>& check) {
  Json out = Json::array();
  for (const auto& row : list) {
    check();
    Json keys = Json::array();
    for (const auto& key : row.keys) {
      check();
      keys.push_back(hex(key));
    }
    out.push_back({{"address", row.address}, {"storageKeys", std::move(keys)}});
  }
  return out;
}
bool same_access(const std::vector<Access>& a, const std::vector<Access>& b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (a[i].address != b[i].address || a[i].keys != b[i].keys)
      return false;
  return true;
}
void access_seed_bound(const Json& call, const RpcSimulationLimits& limits, const std::function<void()>& check) {
  if (!call.contains("accessList") || call["accessList"].is_null())
    return;
  const auto& list = call["accessList"];
  if (!list.is_array())
    throw RpcError(-32602, "Expected accessList array");
  if (list.size() > limits.maximum_access_list_addresses)
    throw RpcError(-32005, "Access list input limit exceeded");
  size_t keys = 0;
  for (const auto& row : list) {
    check();
    if (!row.is_object() || !row.contains("address") || !row["address"].is_string() ||
        row["address"].get_ref<const std::string&>().size() > 42 || !row.contains("storageKeys") ||
        !row["storageKeys"].is_array())
      throw RpcError(-32602, "Invalid access list entry");
    (void)access_address(row["address"]);
    if (row["storageKeys"].size() > limits.maximum_access_list_storage_keys - keys)
      throw RpcError(-32005, "Access list input limit exceeded");
    keys += row["storageKeys"].size();
    for (const auto& key : row["storageKeys"]) {
      check();
      if (!key.is_string() || key.get_ref<const std::string&>().size() != 66 ||
          !access_prefix(key.get_ref<const std::string&>()) || unhex(key.get<std::string>()).size() != 32)
        throw RpcError(-32602, "Expected 32-byte access list storage key");
    }
  }
}
// Validate and own the same bounded RPC message shape before capturing state.
// Fee defaults remain method-specific: calls use zero; access-list discovery
// retains its existing wallet-style defaults after selecting the header.
Json simulation_arguments(Json args, const Int& chain_id, const RpcSimulationLimits& limits,
                          const std::function<void()>& check) {
  for (auto it = args.begin(); it != args.end();)
    if (it.value().is_null())
      it = args.erase(it);
    else
      ++it;
  for (const auto* field :
       {"blobVersionedHashes", "maxFeePerBlobGas", "blobs", "commitments", "proofs", "authorizationList"})
    if (args.contains(field))
      throw RpcError(-32602, "Transaction extension unavailable on Nano network");
  for (const auto* field : {"chainId", "type", "value", "gasPrice", "maxFeePerGas", "maxPriorityFeePerGas"})
    if (args.contains(field))
      (void)access_quantity(args[field], 256, field);
  for (const auto* field : {"gas", "nonce"})
    if (args.contains(field))
      (void)access_quantity(args[field], 64, field);
  if (args.contains("chainId") && quantity(args["chainId"]) != chain_id)
    throw RpcError(-32602, "chainId does not match node");
  if (args.contains("type") && quantity(args["type"]) > 2)
    throw RpcError(-32602, "Transaction type unavailable on Nano network");
  if (args.contains("gasPrice") && (args.contains("maxFeePerGas") || args.contains("maxPriorityFeePerGas")))
    throw RpcError(-32602, "Both legacy and dynamic fees specified");
  if (args.contains("from"))
    args["from"] = access_address(args["from"]);
  else
    args["from"] = "0x0000000000000000000000000000000000000000";
  if (args.contains("to"))
    args["to"] = access_address(args["to"]);
  for (const auto* field : {"input", "data"})
    if (args.contains(field))
      access_data(args[field]);
  access_seed_bound(args, limits, check);
  return args;
}
void access_overrides(State& state, const Json& overrides, const RpcSimulationLimits& limits,
                      const std::function<void()>& check) {
  if (overrides.is_null())
    return;
  if (!overrides.is_object())
    throw RpcError(-32602, "Expected state override object");
  if (overrides.size() > limits.maximum_access_list_addresses)
    throw RpcError(-32005, "State override account limit exceeded");
  size_t slots = 0, code_bytes = 0;
  std::set<std::string> accounts;
  for (const auto& [text, row] : overrides.items()) {
    check();
    const auto account = access_address(Json(text));
    if (!accounts.insert(account).second || !row.is_object())
      throw RpcError(-32602, "Invalid or duplicate state override account");
    for (auto it = row.begin(); it != row.end(); ++it)
      if (it.key() != "nonce" && it.key() != "balance" && it.key() != "code" && it.key() != "state" &&
          it.key() != "stateDiff")
        throw RpcError(-32602, "Unsupported state override field");
    const auto supplied = [&](const char* key) {
      return row.contains(key) && !row[key].is_null();
    };
    if (supplied("state") && supplied("stateDiff"))
      throw RpcError(-32602, "state and stateDiff are mutually exclusive");
    if (supplied("nonce"))
      state.get(account).nonce = access_quantity(row["nonce"], 64, "override nonce");
    if (supplied("balance"))
      state.get(account).balance = access_quantity(row["balance"], 256, "override balance");
    if (supplied("code")) {
      if (!row["code"].is_string())
        throw RpcError(-32602, "Expected override code bytes");
      const auto& raw = row["code"].get_ref<const std::string&>();
      if (!access_prefix(raw) || raw.size() % 2)
        throw RpcError(-32602, "Invalid override code bytes");
      const auto n = (raw.size() - 2) / 2;
      if (code_bytes > limits.maximum_access_list_override_code_bytes ||
          n > limits.maximum_access_list_override_code_bytes - code_bytes)
        throw RpcError(-32005, "State override code limit exceeded");
      auto code = unhex(raw);
      if (code.size() != n)
        throw RpcError(-32602, "Invalid override code bytes");
      code_bytes += n;
      state.get(account).code = std::move(code);
    }
    for (const auto* kind : {"state", "stateDiff"})
      if (supplied(kind)) {
        const auto& fields = row[kind];
        if (!fields.is_object())
          throw RpcError(-32602, "Expected state override storage object");
        if (fields.size() > limits.maximum_access_list_storage_keys - slots)
          throw RpcError(-32005, "State override storage limit exceeded");
        slots += fields.size();
        if (std::string_view(kind) == "state")
          state.get(account).storage.clear();
        std::set<Bytes> seen;
        for (const auto& [key, value] : fields.items()) {
          check();
          if (key.size() != 66 || !access_prefix(key) || !value.is_string() ||
              value.get_ref<const std::string&>().size() != 66 || !access_prefix(value.get_ref<const std::string&>()))
            throw RpcError(-32602, "Expected 32-byte override storage key/value");
          auto k = unhex(key), v = unhex(value.get<std::string>());
          if (k.size() != 32 || v.size() != 32 || !seen.insert(k).second)
            throw RpcError(-32602, "Invalid or duplicate override storage key");
          state.set_storage(account, integer(k), integer(v));
        }
      }
  }
}

} // namespace
RpcStateReadLimits RpcStateReadLimits::from_json(const Json& config) {
  if (!config.is_object())
    throw std::invalid_argument("rpcSimulation.state_read must be an object");
  RpcStateReadLimits out;
  const std::map<std::string, std::pair<size_t*, size_t>> fields = {
      {"maximum_storage_keys", {&out.maximum_storage_keys, 65536}},
      {"maximum_accounts", {&out.maximum_accounts, 1048576}},
      {"maximum_storage_entries", {&out.maximum_storage_entries, 4194304}},
      {"maximum_snapshot_bytes", {&out.maximum_snapshot_bytes, 256 * 1024 * 1024}},
      {"maximum_trie_bytes", {&out.maximum_trie_bytes, 256 * 1024 * 1024}},
      {"maximum_trie_nodes", {&out.maximum_trie_nodes, 12582913}},
      {"maximum_output_bytes", {&out.maximum_output_bytes, 16 * 1024 * 1024}}};
  for (auto it = config.begin(); it != config.end(); ++it) {
    auto field = fields.find(it.key());
    if (field == fields.end())
      throw std::invalid_argument("Unknown rpcSimulation.state_read setting: " + it.key());
    if (!it.value().is_number_integer())
      throw std::invalid_argument("RPC proof limit must be an integer");
    const Int n(it.value().dump());
    if (n < 1 || n > Int(std::to_string(field->second.second)))
      throw std::invalid_argument("RPC proof limit out of range");
    *field->second.first = size_t(u64(n));
  }
  validate_proof_limits(out);
  return out;
}
RpcSimulationLimits RpcSimulationLimits::from_json(const Json& config) {
  if (!config.is_object())
    throw std::invalid_argument("rpcSimulation must be an object");
  for (auto it = config.begin(); it != config.end(); ++it)
    if (it.key() != "timeout_ms" && it.key() != "maximum_access_list_iterations" &&
        it.key() != "maximum_access_list_addresses" && it.key() != "maximum_access_list_storage_keys" &&
        it.key() != "maximum_access_list_override_code_bytes" && it.key() != "state_read")
      throw std::invalid_argument("Unknown rpcSimulation setting: " + it.key());
  auto bounded = [&](const char* key, uint64_t fallback, uint64_t maximum) {
    if (!config.contains(key))
      return fallback;
    if (!config[key].is_number_integer())
      throw std::invalid_argument(std::string("rpcSimulation ") + key + " must be an integer");
    const Int n(config[key].dump());
    if (n < 1 || n > Int(std::to_string(maximum)))
      throw std::invalid_argument(std::string("rpcSimulation ") + key + " out of range");
    return u64(n);
  };
  RpcSimulationLimits out;
  if (config.contains("state_read"))
    out.state_read = RpcStateReadLimits::from_json(config["state_read"]);
  out.timeout = std::chrono::milliseconds(bounded("timeout_ms", out.timeout.count(), 60000));
  out.maximum_access_list_iterations =
      size_t(bounded("maximum_access_list_iterations", out.maximum_access_list_iterations, 1024));
  out.maximum_access_list_addresses =
      size_t(bounded("maximum_access_list_addresses", out.maximum_access_list_addresses, 65536));
  out.maximum_access_list_storage_keys =
      size_t(bounded("maximum_access_list_storage_keys", out.maximum_access_list_storage_keys, 1048576));
  out.maximum_access_list_override_code_bytes =
      size_t(bounded("maximum_access_list_override_code_bytes", out.maximum_access_list_override_code_bytes, 16777216));
  return out;
}
Json Rpc::network_block(const Block& block, bool full) const {
  auto result = full ? block.to_transport_json() : block.to_json(false);
  if (!full)
    result["transactionEncoding"] = "signed-rlp-hashes-v1";
  result["uncleHeaders"] = Json::array();
  for (const auto& header : block.uncles)
    result["uncleHeaders"].push_back(header.to_json());
  auto certificate = chain_.store().certificate_at(block.header.number);
  if (certificate) {
    Json votes = Json::array();
    for (const auto& vote : certificate->votes)
      votes.push_back(encode_vote_message(vote, chain_.genesis().chain_id, chain_.genesis().block.header.hash()));
    result["bftCertificate"] = {
        {"version", 1}, {"round", quantity(Int(std::to_string(certificate->round)))}, {"votes", std::move(votes)}};
  } else if (chain_.genesis().bft_version && block.header.number != 0)
    throw RpcError(-32000, "Missing BFT certificate");
  return result;
}
Json Rpc::network_status() const {
  bool fresh = !network_report_.empty() && std::chrono::steady_clock::now() - network_seen_ < std::chrono::seconds(5);
  Json peers = fresh ? network_report_["peers"] : Json::array();
  Int current = chain_.tip().header.number, highest = current;
  for (const auto& peer : peers)
    highest = std::max(highest, quantity(peer["bestBlock"]));
  return {{"syncing", highest > current},
          {"currentBlock", quantity(current)},
          {"highestBlock", quantity(highest)},
          {"peerCount", peers.size()},
          {"ready", highest == current},
          {"networkConnected", !peers.empty()},
          {"listening", fresh},
          {"peerId", fresh ? network_report_["peerId"] : Json(nullptr)},
          {"addresses", fresh ? network_report_["addresses"] : Json::array()},
          {"peers", peers},
          {"bootnodes", fresh ? network_report_.value("bootnodes", Json::array()) : Json::array()}};
}
std::optional<Block> Rpc::block(const Json& tag) const {
  if (!tag.is_string())
    throw RpcError(-32602, "Expected block tag");
  auto text = tag.get<std::string>();
  if (text == "latest")
    return chain_.tip();
  if (text == "earliest")
    return chain_.store().block_by_number(0);
  // BFT finality is instant, so "safe" and "finalized" name the same certified block.
  if (text == "finalized" || (text == "safe" && chain_.genesis().bft_version)) {
    std::optional<Block> finalized;
    try {
      finalized = chain_.finalized_block();
    } catch (const std::runtime_error& e) {
      throw RpcError(-32000, e.what());
    }
    if (!finalized)
      throw RpcError(-32000, "Finalized block is unavailable for this consensus");
    return finalized;
  }
  if (text == "pending" || text == "safe")
    throw RpcError(-32000, "Block tag is not available yet");
  return chain_.store().block_by_number(quantity(tag));
}
Int Rpc::development_timestamp() const {
  auto tip = chain_.tip();
  Int timestamp;
  if (next_timestamp_)
    timestamp = *next_timestamp_;
  else {
    Int now(std::to_string(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    timestamp = std::max(Int(now + time_offset_), Int(tip.header.timestamp + chain_.genesis().minimum_block_interval));
  }
  u64(timestamp);
  if (timestamp <= tip.header.timestamp)
    throw RpcError(-32602, "Next timestamp must exceed parent timestamp");
  return timestamp;
}
void Rpc::validator_tick() {
  std::lock_guard lock(mutex_);
  block_imports_.expire(admission_now_());
  auto now = std::chrono::steady_clock::now();
  if (bft_) {
    try {
      Int wall(std::to_string(
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
              .count()));
      bft_->tick(now, wall);
      validator_error_.clear();
    } catch (const std::exception& error) {
      validator_error_ = error.what();
    }
    return;
  }
  if (!validating_ || now < validator_due_)
    return;
  validator_due_ = now + std::chrono::seconds(block_time_);
  try {
    if (!network_status()["ready"].get<bool>())
      return;
    auto selected = chain_.next_validator();
    if (!selected || address(*selected) != coinbase_)
      return;
    Int timestamp(std::to_string(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    if (timestamp < chain_.tip().header.timestamp + chain_.genesis().minimum_block_interval)
      return;
    if (chain_.genesis().pos_signature_version) {
      auto wallet = wallets_.get_wallet(coinbase_);
      if (!wallet)
        throw std::runtime_error("producer wallet is locked");
      auto block = chain_.block_template(coinbase_, timestamp);
      block = chain_.resume_signing_proposal(block, wallet->address());
      chain_.reserve_signature(block, wallet->address());
      wallet->sign_block(block, chain_.genesis().chain_id, chain_.genesis().block.header.hash());
      chain_.import_block(block, timestamp);
    } else
      chain_.validate(coinbase_, timestamp);
    validator_error_.clear();
  } catch (const std::exception& e) {
    validator_error_ = e.what();
  }
}
Json Rpc::dispatch(const std::string& method, const Json& p, const Estimate& estimate) {
  if (method == "nano_bftManifest") {
    arity(p, 0, 1);
    if (!p.empty() && !p[0].is_boolean())
      throw RpcError(-32602, "BFT page selector must be boolean");
    if (!bft_)
      return nullptr;
    auto result = bft_->snapshot_page(!p.empty() && p[0].get<bool>(), true);
    if (result.dump().size() > 8 * 1024 * 1024)
      throw RpcError(-32000, "BFT manifest requires further pagination");
    return result;
  }
  if (method == "nano_finality") {
    arity(p, 0, 1);
    std::optional<Int> height;
    if (!p.empty() && !(p[0].is_string() && p[0] == "finalized"))
      height = quantity(p[0]);
    try {
      return chain_.finality_proof(height);
    } catch (const std::exception& e) {
      throw RpcError(-32000, e.what());
    }
  }
  if (method == "nano_verifyFinality") {
    arity(p, 1, 1);
    try {
      return chain_.verify_finality_proof(p[0]);
    } catch (const std::exception& e) {
      throw RpcError(-32000, e.what());
    }
  }
  if (method == "nano_finalityConflict") {
    arity(p, 0, 0);
    auto conflict = chain_.finality_conflict();
    return conflict ? *conflict : Json(nullptr);
  }
  if (method == "nano_doubleVoteEvidence") {
    arity(p, 0, 0);
    if (!bft_)
      return Json::array();
    Json result = Json::array();
    for (auto& entry : bft_->double_vote_evidence())
      result.push_back(std::move(entry));
    return result;
  }
  if (method == "nano_bftTransactionFragment") {
    arity(p, 3, 3);
    if (!bft_)
      throw RpcError(-32001, "BFT proposal unavailable");
    return bft_->proposal_fragment(hash_arg(p[0]), hash_arg(p[1]), u64(quantity(p[2])));
  }
  if (method == "nano_bftExchange" || method == "nano_bftExchangePage" || method == "nano_bftExchangeManifest") {
    const bool manifest = method == "nano_bftExchangeManifest";
    const bool paged = manifest || method == "nano_bftExchangePage";
    arity(p, 0, paged ? 2 : 1);
    bool previous = false;
    if (p.size() == 2) {
      if (!p[1].is_boolean())
        throw RpcError(-32602, "BFT page selector must be boolean");
      previous = p[1].get<bool>();
    }
    if (!bft_)
      return nullptr;
    if (!p.empty() && !p[0].is_null()) {
      auto now = std::chrono::steady_clock::now();
      Int wall(std::to_string(
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
              .count()));
      auto incoming = p[0];
      if (manifest && !incoming.at("proposal").is_null()) {
        bft_->validate_manifest(incoming, now);
        incoming["proposal"] = nullptr;
      }
      bft_->receive(incoming, now, wall);
      // Include newly enabled local votes in this reply, rather than waiting for
      // the periodic tick and another relay exchange. Validation precedes signing.
      bft_->tick(now, wall);
    }
    auto result = paged ? bft_->snapshot_page(previous, manifest) : bft_->snapshot();
    if (manifest && result.dump().size() > 8 * 1024 * 1024)
      throw RpcError(-32000, "BFT manifest requires further pagination");
    return result;
  }

  if (method == "evm_mine" || method == "evm_increaseTime" || method == "evm_setNextBlockTimestamp") {
    if (!dev_mode_)
      throw RpcError(-32601, "Development mode is disabled");
    if (method == "evm_increaseTime") {
      arity(p, 1, 1);
      Int seconds = quantity(p[0]);
      Int now(std::to_string(
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
              .count()));
      u64(Int(now + time_offset_ + seconds));
      time_offset_ += seconds;
      return quantity(seconds);
    }
    if (method == "evm_setNextBlockTimestamp") {
      arity(p, 1, 1);
      Int timestamp = quantity(p[0]);
      u64(timestamp);
      if (timestamp <= chain_.tip().header.timestamp)
        throw RpcError(-32602, "Next timestamp must exceed parent timestamp");
      next_timestamp_ = timestamp;
      return quantity(timestamp);
    }
    arity(p, 0, 0);
    auto timestamp = development_timestamp();
    Block produced;
    if (chain_.genesis().consensus == "pow")
      produced = chain_.mine(coinbase_, timestamp);
    else {
      auto selected = chain_.next_validator();
      if (!selected)
        throw RpcError(-32000, "No active validator");
      if (chain_.genesis().pos_signature_version) {
        auto wallet = wallets_.get_wallet(*selected);
        if (!wallet)
          throw RpcError(-32000, "selected producer wallet must be unlocked");
        produced = chain_.block_template(*selected, timestamp);
        produced = chain_.resume_signing_proposal(produced, wallet->address());
        chain_.reserve_signature(produced, wallet->address());
        wallet->sign_block(produced, chain_.genesis().chain_id, chain_.genesis().block.header.hash());
        chain_.import_block(produced, timestamp);
      } else
        produced = chain_.validate(*selected, timestamp);
    }
    next_timestamp_.reset();
    return hex(produced.header.hash());
  }
  if (method == "evm_snapshot" || method == "evm_revert") {
    if (!dev_mode_)
      throw RpcError(-32601, "Development mode is disabled");
    if (method == "evm_snapshot") {
      arity(p, 0, 0);
      if (snapshots_.size() >= 1024)
        throw RpcError(-32005, "Too many development snapshots");
      auto tip = chain_.tip();
      auto id = next_snapshot_++;
      snapshots_.emplace(id, DevSnapshot{tip.header.number, tip.header.hash(), time_offset_, next_timestamp_});
      return quantity(Int(std::to_string(id)));
    }
    arity(p, 1, 1);
    auto id = u64(quantity(p[0]));
    auto it = snapshots_.find(id);
    if (it == snapshots_.end())
      return false;
    if (!chain_.restore(it->second.number, it->second.hash))
      return false;
    time_offset_ = it->second.time_offset;
    next_timestamp_ = it->second.next_timestamp;
    snapshots_.erase(it, snapshots_.end());
    filters_.clear();
    return true;
  }
  if (method == "web3_clientVersion") {
    arity(p, 0, 0);
    return "Nano/0.1.0/c++20";
  }
  if (method == "web3_sha3") {
    arity(p, 1, 1);
    return hex(keccak(unhex(p[0].get<std::string>())));
  }
  if (method == "eth_chainId" || method == "net_version") {
    arity(p, 0, 0);
    return method == "net_version" ? chain_.genesis().chain_id.get_str() : quantity(chain_.genesis().chain_id);
  }
  if (method == "eth_blockNumber") {
    arity(p, 0, 0);
    return quantity(chain_.tip().header.number);
  }
  if (method == "eth_mining") {
    arity(p, 0, 0);
    return false;
  }
  if (method == "net_listening") {
    arity(p, 0, 0);
    return network_status()["listening"];
  }
  if (method == "eth_syncing") {
    arity(p, 0, 0);
    auto status = network_status();
    if (!status["syncing"].get<bool>())
      return false;
    return Json{
        {"startingBlock", "0x0"}, {"currentBlock", status["currentBlock"]}, {"highestBlock", status["highestBlock"]}};
  }
  if (method == "eth_hashrate") {
    arity(p, 0, 0);
    return "0x0";
  }
  if (method == "net_peerCount") {
    arity(p, 0, 0);
    return quantity(quantity(network_status()["peerCount"]));
  }
  if (method == "eth_protocolVersion") {
    arity(p, 0, 0);
    return "0x41";
  }
  if (method == "eth_feeHistory") {
    arity(p, 2, 3);
    return fee_history(p);
  }
  if (method == "eth_accounts") {
    arity(p, 0, 0);
    return wallets_.addresses();
  }
  if (method == "eth_coinbase") {
    arity(p, 0, 0);
    return coinbase_;
  }
  if (method == "eth_gasPrice" || method == "eth_maxPriorityFeePerGas") {
    arity(p, 0, 0);
    const auto head = chain_.tip_header();
    const auto tip = suggested_tip(head);
    return quantity(
        method == "eth_gasPrice" ? std::min(Int((Int(1) << 256) - 1), Int(head.base_fee.value_or(Int(0)) + tip)) : tip);
  }
  if (method == "eth_getBlockByNumber" || method == "eth_getBlockByHash" ||
      method == "eth_getBlockTransactionCountByNumber" || method == "eth_getBlockTransactionCountByHash" ||
      method == "eth_getTransactionByBlockNumberAndIndex" || method == "eth_getTransactionByBlockHashAndIndex") {
    bool by_hash = method.find("Hash") != std::string::npos;
    bool count = method.find("Count") != std::string::npos;
    bool tx = method.ends_with("AndIndex");
    arity(p, tx ? 2 : 1, count ? 1 : 2);
    auto b = by_hash ? chain_.store().block_by_hash(hash_arg(p[0])) : block(p[0]);
    if (!b)
      return nullptr;
    if (count)
      return quantity(Int(b->transactions.size()));
    if (tx) {
      auto index = quantity(p[1]);
      if (index >= Int(b->transactions.size()))
        return nullptr;
      return tx_json(b->transactions[size_t(u64(index))], &*b, size_t(u64(index)));
    }
    return block_json(*b, p.size() == 2 ? p[1].get<bool>() : false);
  }
  if (method == "eth_getTransactionByHash") {
    arity(p, 1, 1);
    auto hash = hash_arg(p[0]);
    auto mined = chain_.store().transaction(hash);
    if (mined) {
      // Derive mined prices on read, including indexes written before gasPrice existed.
      if (quantity(mined->value("type", Json("0x0"))) >= 2) {
        const auto block = chain_.store().block_by_hash(hash_arg(mined->at("blockHash")));
        if (!block)
          throw std::runtime_error("transaction references missing block");
        const auto tx = Transaction::from_json(*mined);
        (*mined)["gasPrice"] = quantity(tx.effective_gas_price(block->header.base_fee.value_or(Int(0))));
      }
      return *mined;
    }
    auto pending = chain_.pending_transaction(hash);
    return pending ? tx_json(*pending) : Json(nullptr);
  }
  if (method == "eth_getTransactionReceipt") {
    arity(p, 1, 1);
    auto receipt = chain_.store().receipt(hash_arg(p[0]));
    if (!receipt)
      return nullptr;
    auto result = receipt->to_json();
    auto b = chain_.store().block_by_number(receipt->block_number);
    size_t offset = 0;
    if (!b)
      throw std::runtime_error("receipt references missing block");
    for (size_t i = 0; i < u64(receipt->index); ++i) {
      auto previous = chain_.store().receipt(b->transactions.at(i).hash());
      if (!previous)
        throw std::runtime_error("missing previous receipt");
      offset += previous->logs.size();
    }
    for (size_t i = 0; i < result["logs"].size(); ++i) {
      auto& log = result["logs"][i];
      log["blockHash"] = hex(receipt->block_hash);
      log["blockNumber"] = quantity(receipt->block_number);
      log["transactionHash"] = hex(receipt->transaction_hash);
      log["transactionIndex"] = quantity(receipt->index);
      log["logIndex"] = quantity(Int(offset + i));
      log["removed"] = false;
    }
    result["effectiveGasPrice"] = quantity(
        b->transactions.at(size_t(u64(receipt->index))).tx.effective_gas_price(b->header.base_fee.value_or(Int(0))));
    return result;
  }
  if (method == "eth_sign" || method == "personal_sign" || method == "eth_signTypedData" ||
      method == "eth_signTypedData_v4" || method == "eth_signTransaction" || method == "eth_sendTransaction")
    return account_request(method, p, estimate);
  if (method == "eth_sendRawTransaction") {
    arity(p, 1, 1);
    const auto& raw = p[0].get_ref<const std::string&>();
    if (raw.size() > 2 * 1024 * 1024 + 2)
      throw RpcError(-32000, "transaction exceeds Nano pool byte limit");
    Bytes bytes;
    Int chain_id;
    try {
      bytes = unhex(raw);
      chain_id = envelope_chain_id(bytes);
    } catch (const std::invalid_argument&) {
      // Only a proven foreign envelope bypasses local work admission. Malformed
      // hex/RLP has no authenticated chain ID and shares the same bounded budget
      // as malformed gossip, across connections, batches and transports.
      charge_transactions(1);
      throw;
    }
    if (chain_id != chain_.genesis().chain_id)
      throw std::invalid_argument("wrong chain ID");
    charge_transactions(1);
    auto tx = SignedTransaction::decode(bytes);
    if (!chain_.submit(tx))
      throw RpcError(-32000, "Transaction rejected by pool");
    return hex(tx.hash());
  }
  if (method == "txpool_content" || method == "txpool_status") {
    arity(p, 0, 0);
    auto result = chain_.pool_info(method == "txpool_content");
    for (const auto* field : {"pending", "queued"}) {
      if (method == "txpool_status")
        result[field] = quantity(Int(std::to_string(result.at(field).get<uint64_t>())));
      else
        for (auto& account : result[field])
          for (auto& tx : account)
            if (quantity(tx.value("type", Json("0x0"))) >= 2)
              tx["gasPrice"] = tx.at("maxFeePerGas");
    }
    return result;
  }
  if (method == "nno_startValidating" || method == "nno_stopValidating") {
    arity(p, 0, 0);
    if (chain_.genesis().bft_version)
      throw RpcError(-32000,
                     "BFT validation is controlled by the durable reactor; use the BFT node or validator runtime");
    if (!wallets_.get_wallet(coinbase_))
      throw RpcError(-32000, "Configured coinbase wallet must be unlocked");
    if (method == "nno_stopValidating") {
      validating_ = false;
      return true;
    }
    if (chain_.genesis().consensus != "pos")
      throw RpcError(-32000, "Validation requires Proof of Stake");
    if (validating_)
      return true;
    bool eligible = false;
    auto validators = chain_.validators();
    for (const auto& validator : validators)
      if (address(validator["address"]) == coinbase_ && validator["is_active"].get<bool>())
        eligible = true;
    auto selected = chain_.next_validator();
    if (validators.empty() && selected && address(*selected) == coinbase_)
      eligible = true;
    if (!eligible)
      throw RpcError(-32000, "Configured coinbase is not an active validator");
    validating_ = true;
    validator_error_.clear();
    validator_due_ = std::chrono::steady_clock::now();
    return true;
  }
  if (method == "nno_registerValidator" || method == "nno_addStake" || method == "nno_withdrawStake" ||
      method == "nno_requestExit") {
    bool withdraw = method == "nno_withdrawStake", exit = method == "nno_requestExit";
    arity(p, (withdraw || exit) ? 1 : 2, (withdraw || exit) ? 1 : 2);
    auto sender = address(p[0].get<std::string>());
    const auto& target = chain_.genesis().staking_contract;
    if (target.empty() || chain_.state().get(target).code.empty())
      throw RpcError(-32000, "Staking contract is not deployed");
    auto signature = exit                       ? std::string("requestExit()")
                     : withdraw                 ? std::string("withdrawStake()")
                     : method == "nno_addStake" ? std::string("addStake()")
                                                : std::string("registerValidator()");
    auto selector = keccak(Bytes(signature.begin(), signature.end()));
    selector.resize(4);
    Int value = (withdraw || exit) ? Int(0) : quantity(p[1]);
    if (!withdraw && !exit && value == 0)
      throw RpcError(-32602, "Stake amount must be positive");
    Json tx = {{"from", sender}, {"to", target}, {"value", quantity(value)}, {"data", hex(selector)}};
    // The inclusion block changes lockedUntil even if the estimate sees the same height.
    Int gas_estimate = quantity(estimate ? estimate(tx) : dispatch("eth_estimateGas", Json::array({tx})));
    tx["gas"] = quantity(std::min(chain_.tip().header.gas_limit, Int(gas_estimate + 25000)));
    return account_request("eth_sendTransaction", Json::array({tx}), estimate);
  }
  if (method == "nno_getStake") {
    arity(p, 1, 1);
    auto addr = address(p[0].get<std::string>());
    try {
      return quantity(chain_.stake(addr));
    } catch (const std::exception&) {
      throw RpcError(-32000, "Staking query failed");
    }
  }
  if (method == "nno_getValidators") {
    arity(p, 0, 0);
    return chain_.validators();
  }
  if (method == "eth_call" || method == "eth_estimateGas" || method == "eth_createAccessList")
    return prepare_simulation(method, p)();
  if (method == "eth_getLogs") {
    arity(p, 1, 1);
    return logs(p[0]);
  }
  if (method == "eth_newFilter" || method == "eth_newBlockFilter" || method == "eth_newPendingTransactionFilter") {
    bool is_logs = method == "eth_newFilter";
    arity(p, is_logs ? 1 : 0, is_logs ? 1 : 0);
    if (filters_.size() >= 1024)
      throw RpcError(-32005, "Too many filters");
    auto f = stream(is_logs                          ? "logs"
                    : method == "eth_newBlockFilter" ? "newHeads"
                                                     : "newPendingTransactions",
                    is_logs ? p[0] : Json::object());
    auto id = f.id;
    filters_.emplace(id, std::move(f));
    return id;
  }
  if (method == "eth_uninstallFilter") {
    arity(p, 1, 1);
    return filters_.erase(p[0].get<std::string>()) != 0;
  }
  if (method == "eth_getFilterChanges" || method == "eth_getFilterLogs") {
    arity(p, 1, 1);
    auto it = filters_.find(p[0].get<std::string>());
    if (it == filters_.end())
      throw RpcError(-32000, "Filter not found");
    if (method == "eth_getFilterLogs") {
      if (it->second.type != "logs")
        throw RpcError(-32602, "Not a log filter");
      return logs(it->second.criteria);
    }
    auto changes = poll(it->second);
    if (it->second.type == "newHeads")
      for (auto& header : changes)
        header = header["hash"];
    return changes;
  }
  if (method == "nano_networkReport") {
    arity(p, 2, 2);
    if (!token_matches(network_token_, p[0]))
      throw RpcError(-32001, "Unauthorized network report");
    const auto& report = p[1];
    if (!report.is_object() || !report.at("peerId").is_string() ||
        report.at("peerId").get<std::string>().size() > 128 || !report.at("addresses").is_array() ||
        report.at("addresses").size() > 32 || !report.at("peers").is_array() || report.at("peers").size() > 50)
      throw RpcError(-32602, "Invalid network report");
    for (const auto& addr : report["addresses"])
      if (!addr.is_string() || addr.get<std::string>().size() > 1024)
        throw RpcError(-32602, "Invalid listen address");
    for (const auto& peer : report["peers"]) {
      if (!peer.at("peerId").is_string() || peer.at("peerId").get<std::string>().size() > 128)
        throw RpcError(-32602, "Invalid peer");
      u64(quantity(peer.at("bestBlock")));
    }
    if (beacon_sync_) {
      std::vector<uint64_t> slots;
      for (const auto& peer : report["peers"])
        if (peer.contains("beaconHeadSlot")) {
          if (!peer.at("beaconHeadSlot").is_number_unsigned())
            throw RpcError(-32602, "Invalid Beacon peer slot");
          slots.push_back(peer.at("beaconHeadSlot").get<uint64_t>());
        }
      beacon_sync_->report(std::move(slots));
    }
    network_report_ = report;
    network_seen_ = std::chrono::steady_clock::now();
    return true;
  }
  if (method == "nno_getNodes") {
    arity(p, 0, 0);
    auto status = network_status();
    return Json{{"rpcNodes", Json::array()},
                {"bootnodes", status["bootnodes"]},
                {"connectedPeers", status["peers"]},
                {"totalPeers", status["peerCount"]}};
  }
  if (method == "nno_getNetworkInfo") {
    arity(p, 0, 0);
    auto status = network_status();
    auto tip = chain_.tip();
    return Json{
        {"network",
         {{"name", "Nano"},
          {"chainId", u64(chain_.genesis().chain_id)},
          {"consensus", chain_.genesis().consensus},
          {"bftVersion", chain_.genesis().bft_version},
          {"stakingContract",
           chain_.genesis().staking_contract.empty() ? Json(nullptr) : Json(chain_.genesis().staking_contract)}}},
        {"node",
         {{"version", "0.1.0"},
          {"validating", validating_},
          {"validationError", validator_error_.empty() ? Json(nullptr) : Json(validator_error_)},
          {"peerId", status["peerId"]},
          {"listenAddresses", status["addresses"]},
          {"listening", status["listening"]}}},
        {"chain",
         {{"blockNumber", u64(tip.header.number)},
          {"latestBlockHash", hex(tip.header.hash())},
          {"gasLimit", u64(tip.header.gas_limit)}}},
        {"peers", {{"count", status["peerCount"]}, {"maxPeers", 50}, {"connected", status["peers"]}}}};
  }
  if (method == "nano_networkStatus") {
    arity(p, 0, 0);
    auto tip = chain_.tip();
    return Json{{"capellaIpc", bool(capella_)},
                {"bellatrixIpc", bool(bellatrix_)},
                {"altairIpc", bool(altair_)},
                {"chain_id", u64(chain_.genesis().chain_id)},
                {"network_id", u64(chain_.genesis().chain_id)},
                {"best_block", u64(tip.header.number)},
                {"best_hash", hex(tip.header.hash())},
                {"genesis_hash", hex(chain_.genesis().block.header.hash())},
                {"cursor", chain_.event_cursor()},
                {"gossip_epoch", chain_.event_epoch()},
                {"version", "nano/1.0.0"}};
  }
  if (method == "nano_beginBftImport" || method == "nano_finishBftImport") {
    arity(p, 2, 2);
    if (!token_matches(network_token_, p[0]))
      throw RpcError(-32001, "Unauthorized BFT import");
    if (!bft_)
      throw RpcError(-32001, "BFT reactor unavailable");
    auto now = std::chrono::steady_clock::now();
    try {
      if (method == "nano_beginBftImport") {
        if (p[1].dump().size() > 8 * 1024 * 1024)
          throw BlockImportLimit("BFT manifest capacity exceeded");
        bft_->validate_manifest(p[1], now);
        return block_imports_.begin_proposal(p[1], admission_now_());
      }
      auto id = p[1].get<std::string>();
      if (id.size() != 34)
        throw RpcError(-32602, "Invalid BFT import identifier");
      auto envelope = block_imports_.finish_proposal(id, admission_now_());
      Int wall(std::to_string(
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
              .count()));
      // Assembly never grants vote/commit authority. Recheck the live height/round,
      // execute the complete proposal, and validate votes through the ordinary path.
      bft_->receive(envelope, now, wall);
      bft_->tick(now, wall);
      return Json{{"received", true},
                  {"blockHash", envelope.at("proposal").at("hash")},
                  {"height", envelope.at("height")},
                  {"round", envelope.at("round")}};
    } catch (const BlockImportLimit& e) {
      throw RpcError(-32005, e.what());
    }
  }
  if (method == "nano_beginBlockImport" || method == "nano_appendBlockImport" || method == "nano_finishBlockImport" ||
      method == "nano_abortBlockImport" || method == "nano_appendKnownBlockImport") {
    arity(p, method == "nano_appendBlockImport" ? 4 : 2, method == "nano_appendBlockImport" ? 4 : 2);
    if (!token_matches(network_token_, p[0]))
      throw RpcError(-32001, "Unauthorized block import");
    auto now = admission_now_();
    try {
      if (method == "nano_beginBlockImport") {
        const auto& manifest = p[1];
        auto header = Header::from_json(manifest.at("block"));
        auto tip = chain_.tip();
        if (header.parent_hash != tip.header.hash() || header.number != tip.header.number + 1)
          throw RpcError(-32602, "Import must extend the current canonical tip");
        return block_imports_.begin(manifest, now);
      }
      auto id = p[1].get<std::string>();
      if (id.size() != 34)
        throw RpcError(-32602, "Invalid block import identifier");
      if (method == "nano_abortBlockImport")
        return block_imports_.abort(id, now);
      if (method == "nano_appendBlockImport")
        return block_imports_.append(id, u64(quantity(p[2])), p[3], now);
      if (method == "nano_appendKnownBlockImport")
        // Local txpool copies only spare the transfer; finish still re-executes the block.
        return block_imports_.append_known(
            id,
            [this](const std::string& hash) -> std::optional<Bytes> {
              auto tx = chain_.pending_transaction(unhex(hash));
              if (!tx)
                return std::nullopt;
              return tx->raw();
            },
            now);
      auto block = block_imports_.finish(id, now);
      // The transfer has no authority of its own. Reuse all ordinary execution,
      // producer, root and certificate checks before committing the completed block.
      return dispatch("validator_submitBlock", Json::array({std::move(block)}));
    } catch (const BlockImportLimit& e) {
      throw RpcError(-32005, e.what());
    }
  }
  if (method == "nano_networkBlockManifest" || method == "nano_networkBlockManifestAt") {
    arity(p, 1, 1);
    auto block = method == "nano_networkBlockManifest" ? chain_.store().block_by_hash(hash_arg(p[0]))
                                                       : chain_.store().block_by_number(quantity(p[0]));
    if (!block)
      throw RpcError(-32001, "Unknown block");
    Json result = {{"version", 1}, {"block", network_block(*block, false)}};
    if (result.dump().size() > 8 * 1024 * 1024)
      throw RpcError(-32000, "Block manifest requires further pagination");
    return result;
  }
  if (method == "nano_networkTransactionFragment") {
    arity(p, 3, 3);
    auto block_hash = hash_arg(p[0]), tx_hash = hash_arg(p[1]);
    uint64_t offset;
    try {
      offset = u64(quantity(p[2]));
    } catch (const std::exception&) {
      throw RpcError(-32602, "Invalid fragment offset");
    }
    constexpr size_t chunk_bytes = 256 * 1024;
    if (offset % chunk_bytes)
      throw RpcError(-32602, "Fragment offset must be aligned");
    auto stored = chain_.store().transaction(tx_hash);
    if (!stored)
      throw RpcError(-32001, "Unknown transaction");
    if (stored->at("blockHash") != hex(block_hash))
      throw RpcError(-32602, "Transaction does not belong to requested block");
    SignedTransaction tx{Transaction::from_json(*stored), quantity(stored->at("v")), quantity(stored->at("r")),
                         quantity(stored->at("s"))};
    auto raw = tx.raw();
    if (tx.hash() != tx_hash)
      throw RpcError(-32000, "Stored transaction hash mismatch");
    if (offset >= raw.size())
      throw RpcError(-32602, "Fragment offset outside transaction");
    const size_t end = static_cast<size_t>(offset) + std::min(chunk_bytes, raw.size() - static_cast<size_t>(offset));
    return Json{{"version", 1},
                {"blockHash", hex(block_hash)},
                {"transactionHash", hex(tx_hash)},
                {"offset", quantity(Int(std::to_string(offset)))},
                {"total", quantity(Int(raw.size()))},
                {"next", end == raw.size() ? Json(nullptr) : Json(quantity(Int(end)))},
                {"data", hex(Bytes(raw.begin() + static_cast<size_t>(offset), raw.begin() + end))}};
  }
  if (method == "nano_networkBlocks") {
    arity(p, 1, 1);
    Int start = quantity(p[0]), height = chain_.tip().header.number;
    Json result = {{"blocks", Json::array()}, {"total", u64(height)}, {"start", u64(Int(start + 1))}};
    auto& blocks = result["blocks"];
    size_t size = result.dump().size();
    // Eight MiB is a batching target, not a reason to hide an existing first
    // block. Keep the complete peer page within the 16 MiB transport envelope.
    constexpr size_t target = 8 * 1024 * 1024, maximum = 16 * 1024 * 1024 - 1024;
    for (Int number = start + 1; number <= height && number <= start + 50; ++number) {
      auto b = chain_.store().block_by_number(number);
      if (!b)
        throw RpcError(-32000, "Missing block");
      auto json = network_block(*b);
      auto addition = json.dump().size() + (blocks.empty() ? 0 : 1);
      if (!blocks.empty() && addition > target - std::min(size, target))
        break;
      if (addition > maximum - size)
        throw RpcError(-32000, "Block requires transport beyond the single-page size limit");
      size += addition;
      blocks.push_back(std::move(json));
    }
    return result;
  }
  if (method == "nano_gossipPage") {
    arity(p, 4, 4);
    return chain_.gossip_page(u64(quantity(p[0])), p[1].get<std::string>(), p[2].get<std::string>(), p[3].get<bool>());
  }
  if (method == "nano_receiveTransactions") {
    arity(p, 1, 1);
    const auto& batch = p[0];
    if (!batch.is_array() || batch.size() > 50)
      throw RpcError(-32602, "gossip batch exceeds 50 transactions");
    size_t total = 0;
    for (const auto& raw : batch) {
      if (!raw.is_string() || raw.get_ref<const std::string&>().size() > 2 * 1024 * 1024 + 2)
        throw RpcError(-32602, "invalid gossip transaction size");
      total += raw.get_ref<const std::string&>().size();
      if (total > 8 * 1024 * 1024)
        throw RpcError(-32602, "gossip batch exceeds byte limit");
    }
    // Shape/aggregate limits above remain atomic. Exclude only envelopes with
    // a proven foreign chain ID; malformed items still reserve local work.
    // Reserve the complete local portion before decoding signatures or submitting.
    std::vector<Bytes> payloads(batch.size());
    std::vector<bool> local(batch.size(), false);
    size_t work = 0;
    for (size_t i = 0; i < batch.size(); ++i) {
      try {
        auto raw = unhex(batch[i].get_ref<const std::string&>());
        if (envelope_chain_id(raw) != chain_.genesis().chain_id)
          continue;
        payloads[i] = std::move(raw);
        local[i] = true;
        ++work;
      } catch (const std::invalid_argument&) {
        ++work;
      }
    }
    charge_transactions(work);
    Json accepted = Json::array();
    for (size_t i = 0; i < batch.size(); ++i) {
      if (!local[i]) {
        accepted.push_back(false);
        continue;
      }
      try {
        auto tx = SignedTransaction::decode(payloads[i]);
        bool known =
            chain_.pending_transaction(tx.hash()).has_value() || chain_.store().transaction(tx.hash()).has_value();
        accepted.push_back(known || chain_.submit(tx));
      } catch (const std::invalid_argument&) {
        accepted.push_back(false);
      }
    }
    return Json{{"processed", batch.size()}, {"accepted", accepted}};
  }
  if (method == "nano_networkEventRefs") {
    arity(p, 2, 2);
    return chain_.block_reference_page(u64(quantity(p[0])), p[1].get<std::string>());
  }
  if (method == "nano_networkEvents") {
    arity(p, 1, 1);
    auto cursor = u64(quantity(p[0]));
    auto events = chain_.events_since(cursor);
    Json result = Json::array();
    size_t size = 128;
    for (const auto& event : events) {
      Json value;
      if (event.type == "block") {
        auto b = chain_.store().block_by_hash(unhex(event.value.at("hash")));
        if (b) {
          value = network_block(*b);
        }
      } else {
        auto hash = unhex(event.value.get<std::string>());
        auto tx = chain_.pending_transaction(hash);
        if (tx)
          value = hex(tx->raw());
        else {
          auto stored = chain_.store().transaction(hash);
          if (stored) {
            SignedTransaction mined{Transaction::from_json(*stored), quantity(stored->at("v")),
                                    quantity(stored->at("r")), quantity(stored->at("s"))};
            value = hex(mined.raw());
          }
        }
      }
      if (result.size() >= 50)
        break;
      if (!value.is_null()) {
        Json entry = {{"type", event.type}, {"value", std::move(value)}};
        auto addition = entry.dump().size() + (result.empty() ? 0 : 1);
        if (!result.empty() && addition > 8 * 1024 * 1024 - std::min(size, size_t(8 * 1024 * 1024)))
          break;
        if (addition > 16 * 1024 * 1024 - 1024 - size)
          throw RpcError(-32000, "Event requires transport beyond the single-page size limit");
        size += addition;
        result.push_back(std::move(entry));
      }
      cursor = event.sequence;
    }
    return Json{{"cursor", cursor}, {"events", result}};
  }
  if (method == "validator_getBlockTemplate") {
    arity(p, 1, 1);
    auto coinbase = address(p[0].get<std::string>());
    auto now = Int(std::to_string(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    auto timestamp = std::max(now, Int(chain_.tip().header.timestamp + chain_.genesis().minimum_block_interval));
    if (timestamp > now + chain_.genesis().maximum_future_drift)
      throw RpcError(-32000, "Next permitted timestamp is too far in the future");
    auto candidate = chain_.block_template(coinbase, timestamp);
    auto result = candidate.to_json(true);
    result["blockNumber"] = quantity(candidate.header.number);
    result["coinbase"] = candidate.header.coinbase;
    result["posSignatureVersion"] = chain_.genesis().pos_signature_version;
    result["bftVersion"] = chain_.genesis().bft_version;
    result["genesisHash"] = hex(chain_.genesis().block.header.hash());
    return result;
  }
  if (method == "validator_submitBlock") {
    arity(p, 1, 1);
    try {
      auto candidate = Block::from_json(p[0]);
      if (p[0].contains("coinbase") &&
          address(p[0]["coinbase"].get<std::string>()) != address(candidate.header.coinbase))
        throw std::invalid_argument("coinbase alias mismatch");
      if (p[0].contains("blockNumber") && quantity(p[0]["blockNumber"]) != candidate.header.number)
        throw std::invalid_argument("block number alias mismatch");
      auto now = Int(std::to_string(
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
              .count()));
      if (candidate.header.number == 0 ||
          transactions_root(candidate.transactions) != candidate.header.transactions_root)
        throw std::invalid_argument("invalid submitted block");
      chain_.verify_authentication(candidate);
      auto existing = chain_.store().block_by_hash(candidate.header.hash());
      if (p[0].contains("bftCertificate")) {
        const auto& proof = p[0].at("bftCertificate");
        if (!proof.is_object() || proof.size() != 3 || !proof.at("version").is_number_integer() ||
            proof.at("version") != 1 || !proof.at("round").is_string() ||
            proof.at("round").get_ref<const std::string&>().size() > 18 || !proof.at("votes").is_array() ||
            proof.at("votes").empty())
          throw std::invalid_argument("invalid BFT certificate envelope");
        auto round = u64(quantity(proof.at("round")));
        if (quantity(Int(std::to_string(round))) != proof.at("round").get_ref<const std::string&>())
          throw std::invalid_argument("noncanonical BFT round");
        auto validators = chain_.voting_set();
        if (existing) {
          auto stored = chain_.store().certificate_at(candidate.header.number);
          if (!stored)
            throw std::invalid_argument("existing block has no certificate");
          validators = stored->validators;
        } else if (candidate.header.number <= chain_.tip_header().number) {
          // A competing block at a finalized height: decode its votes with that
          // height's authenticated set so a valid conflict is detected, not lost.
          if (auto stored = chain_.store().certificate_at(candidate.header.number))
            validators = stored->validators;
        }
        if (proof.at("votes").size() > validators.size())
          throw std::invalid_argument("too many certificate votes");
        std::vector<FinalityVote> votes;
        for (const auto& encoded : proof.at("votes")) {
          if (!encoded.is_string())
            throw std::invalid_argument("certificate vote must be a bounded wire string");
          votes.push_back(decode_vote_message(encoded.get_ref<const std::string&>(), validators,
                                              chain_.genesis().chain_id, chain_.genesis().block.header.hash(),
                                              u64(candidate.header.number), round));
        }
        if (!verify_commit_certificate(votes, validators, u64(candidate.header.number), round, candidate.header.hash(),
                                       chain_.genesis().chain_id, chain_.genesis().block.header.hash()))
          throw std::invalid_argument("invalid BFT commit certificate");
        if (!existing)
          chain_.import_certified_block(candidate, round, votes, now);
      } else if (chain_.genesis().bft_version)
        throw std::invalid_argument("BFT block requires certificate");
      else if (!existing)
        chain_.import_block(candidate, now);
      if (existing)
        candidate = std::move(*existing);
      const auto revision = chain_.genesis().evm_revision;
      const Int burned_price = (revision == EvmRevision::Paris || revision >= EvmRevision::Shanghai)
                                   ? candidate.header.base_fee.value_or(Int(0))
                                   : Int(0);
      Int fees = 0;
      for (const auto& tx : candidate.transactions) {
        auto receipt = chain_.store().receipt(tx.hash());
        if (!receipt)
          throw std::runtime_error("missing committed receipt");
        const Int producer_price = tx.tx.effective_gas_price(candidate.header.base_fee.value_or(Int(0))) - burned_price;
        fees += receipt->gas_used * producer_price;
      }
      return Json{{"success", true},
                  {"blockHash", hex(candidate.header.hash())},
                  {"blockNumber", quantity(candidate.header.number)},
                  {"gasUsed", quantity(candidate.header.gas_used)},
                  {"transactionCount", candidate.transactions.size()},
                  {"blockReward", quantity(ProofOfStake::block_reward)},
                  {"gasFees", quantity(fees)},
                  {"totalReward", quantity(Int(ProofOfStake::block_reward + fees))}};
    } catch (const std::exception& e) {
      return Json{{"success", false}, {"error", e.what()}};
    }
  }
  if (method == "validator_isSelected") {
    arity(p, 1, 1);
    auto addr = address(p[0].get<std::string>());
    auto selected = chain_.next_validator();
    return Json{{"selected", selected && address(*selected) == addr},
                {"selectedValidator", selected ? Json(*selected) : Json(nullptr)},
                {"blockNumber", quantity(chain_.tip().header.number)},
                {"yourAddress", addr}};
  }
  if (method == "validator_getPendingTransactions") {
    arity(p, 0, 1);
    Int limit = p.empty() ? chain_.tip().header.gas_limit : quantity(p[0]);
    Json result = Json::array();
    for (const auto& tx : chain_.pending_transactions(limit))
      result.push_back(tx_json(tx));
    return result;
  }
  if (method == "validator_getSyncStatus") {
    arity(p, 0, 0);
    return network_status();
  }
  throw RpcError(-32601, "Method not found");
}
std::function<Json()> Rpc::prepare_state_read(const std::string& method, const Json& params,
                                              const std::function<void()>& cancelled) {
  const bool proof = method == "eth_getProof", storage = method == "eth_getStorageAt";
  arity(params, proof ? 3 : storage ? 2 : 1, proof ? 3 : storage ? 3 : 2);
  const auto limits = simulation_limits_;
  validate_proof_limits(limits.state_read);
  if (limits.timeout.count() <= 0 || limits.timeout > std::chrono::seconds(60) || !limits.now)
    throw RpcError(-32602, "Invalid RPC state-read timeout");
  const auto deadline = limits.now() + limits.timeout;
  auto check = [deadline, now = limits.now, cancelled] {
    if (cancelled)
      cancelled();
    if (now() >= deadline)
      throw ExecutionCancelled("RPC state-read execution timeout");
  };
  check();
  const auto account = proof ? access_address(params[0]) : address(params[0].get<std::string>());
  std::vector<Int> keys;
  Int position = 0;
  Json tag = "latest";
  if (proof) {
    if (!params[1].is_array())
      throw RpcError(-32602, "Expected storage key array");
    if (params[1].size() > limits.state_read.maximum_storage_keys)
      throw RpcError(-32005, "Proof storage key limit exceeded");
    keys.reserve(params[1].size());
    for (const auto& value : params[1]) {
      check();
      keys.push_back(proof_storage_key(value));
    }
    tag = params[2];
  } else {
    if (storage)
      position = quantity(params[1]);
    if (params.size() > (storage ? 2u : 1u))
      tag = params[storage ? 2 : 1];
  }
  const auto selector = simulation_block_selector(std::move(tag), false);
  // Pending nonce retains its original mempool semantics. There is no persisted
  // pending state root to use for the other readers or a Merkle proof.
  if (method == "eth_getTransactionCount" && selector.tag == "pending") {
    const auto nonce = chain_.pending_nonce(account);
    return [nonce, check, maximum = limits.state_read.maximum_output_bytes] {
      check();
      Json out = quantity(nonce);
      if (out.dump().size() > maximum)
        throw RpcError(-32005, "State-read response byte limit exceeded");
      return out;
    };
  }
  // Selection itself is part of the detached worker: even a legacy header may
  // require a bounded scan of a large persisted body. No Block or transaction is
  // cloned/decoded for these readers, and no storage callback runs under Rpc's
  // mutex. All phases retain the same deadline established above.
  const auto required = selector.canonical_required;
  const auto* chain = &chain_;
  const auto* store = &chain_.store();
  return [selector, account, keys = std::move(keys), position, method, proof, storage, limits, check, required, chain,
          store] {
    check();
    std::optional<Header> selected;
    try {
      const auto context = chain->state_read_context(limits.state_read.maximum_snapshot_bytes, check);
      if (selector.hash_selected)
        selected = store->header_by_hash(selector.hash, limits.state_read.maximum_snapshot_bytes, check);
      else {
        const auto& tag = selector.tag;
        if (!tag.is_string())
          throw RpcError(-32602, "Expected block tag");
        const auto& text = tag.get_ref<const std::string&>();
        if (text == "latest")
          selected = context.tip;
        else if (text == "finalized" || (text == "safe" && chain->genesis().bft_version)) {
          if (!context.finalized && chain->genesis().bft_version)
            throw RpcError(-32000, "BFT finality halted: conflicting commit certificate recorded");
          if (!context.finalized)
            throw RpcError(-32000, "Finalized block is unavailable for this consensus");
          selected = context.finalized;
        } else if (text == "pending" || text == "safe")
          throw RpcError(-32000, "Block tag is not available yet");
        else
          selected = store->header_by_number(text == "earliest" ? Int(0) : quantity(tag),
                                             limits.state_read.maximum_snapshot_bytes, check);
      }
    } catch (const std::length_error&) {
      throw RpcError(-32005, "Serialized execution header byte limit exceeded");
    }
    if (!selected)
      throw RpcError(selector.object ? -32001 : -32000, "Unknown block");
    check();
    const auto header = std::move(*selected);
    SerializedExecutionState snapshot;
    try {
      snapshot =
          store->serialized_state_at(header.number, header.hash(), limits.state_read.maximum_snapshot_bytes, check);
    } catch (const std::length_error&) {
      throw RpcError(-32005, "Serialized execution state byte limit exceeded");
    }
    if (!snapshot.canonical)
      throw RpcError(-32000, required ? "Selected block is not canonical" : "Selected block state is unavailable");
    if (!snapshot.encoded)
      throw RpcError(-32000, "State unavailable");
    check();
    try {
      auto captured = decode_execution_state(*snapshot.encoded, header, account, limits.state_read, check);
      if (proof)
        return execution_state_proof(std::move(captured), account, keys, limits.state_read, check);
      check();
      Json response;
      if (storage) {
        const auto found = captured.account.storage.find(position);
        response = hex(bytes(found == captured.account.storage.end() ? Int(0) : found->second, 32));
      } else if (method == "eth_getCode") {
        if (limits.state_read.maximum_output_bytes < 4 ||
            captured.account.code.size() > (limits.state_read.maximum_output_bytes - 4) / 2)
          throw RpcError(-32005, "State-read response byte limit exceeded");
        response = hex(captured.account.code);
      } else
        response = quantity(method == "eth_getBalance" ? captured.account.balance : captured.account.nonce);
      if (response.dump().size() > limits.state_read.maximum_output_bytes)
        throw RpcError(-32005, "State-read response byte limit exceeded");
      check();
      return response;
    } catch (const MptProofLimitExceeded& error) {
      throw RpcError(-32005, error.what());
    } catch (const RpcError& error) {
      if (error.code == -32602)
        throw RpcError(-32603, "Persisted state encoding invalid");
      throw;
    } catch (const Json::exception&) {
      throw RpcError(-32603, "Persisted state encoding invalid");
    } catch (const std::invalid_argument&) {
      throw RpcError(-32603, "Persisted state encoding invalid");
    } catch (const std::overflow_error&) {
      throw RpcError(-32603, "Persisted state encoding invalid");
    }
  };
}
std::function<Json()> Rpc::prepare_access_list(const Json& p, const std::function<void()>& cancelled) {
  arity(p, 1, 3);
  if (!p[0].is_object())
    throw RpcError(-32602, "Expected call object");
  const auto limits = simulation_limits_;
  if (limits.timeout.count() <= 0 || !limits.now || !limits.maximum_access_list_iterations ||
      !limits.maximum_access_list_addresses || !limits.maximum_access_list_storage_keys ||
      !limits.maximum_access_list_override_code_bytes)
    throw RpcError(-32602, "Invalid access list simulation limits");
  const auto deadline = limits.now() + limits.timeout;
  auto check = [deadline, now = limits.now, cancelled] {
    if (cancelled)
      cancelled();
    if (now() >= deadline)
      throw ExecutionCancelled("RPC access list execution timeout");
  };
  check();
  Json args = simulation_arguments(p[0], chain_.genesis().chain_id, limits, check);
  const auto revision = chain_.genesis().evm_revision;
  const auto chain_id = chain_.genesis().chain_id;
  Json tag = p.size() > 1 && !p[1].is_null() ? p[1] : Json("latest");
  std::optional<Block> selected;
  std::optional<State> state;
  std::map<Int, Bytes> ancestors;
  std::function<std::pair<Header, State>()> pending;
  auto selector = simulation_block_selector(std::move(tag), true);
  tag = std::move(selector.tag);
  const bool hash_selected = selector.hash_selected, canonical_required = selector.canonical_required;
  const auto requested_hash = std::move(selector.hash);
  if (hash_selected)
    selected = chain_.store().block_by_hash(requested_hash);
  else if (tag == "pending") {
    Int now(std::to_string(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    if (dev_mode_)
      now = development_timestamp();
    auto snapshot = chain_.pending_snapshot(coinbase_, now, check);
    selected = Block{};
    selected->header = std::move(snapshot.header);
    ancestors = std::move(snapshot.ancestors);
    pending = std::move(snapshot.execute);
  } else {
    if (!tag.is_string())
      throw RpcError(-32602, "Expected block tag or selector");
    const auto& text = tag.get_ref<const std::string&>();
    if (text != "latest" && text != "earliest" && text != "finalized" && text != "safe")
      (void)access_quantity(tag, 64, "blockNumber");
    selected = block(tag);
  }
  if (!selected)
    throw RpcError(-32000, "Unknown block");
  check();
  if (!pending) {
    const auto canonical = chain_.store().block_by_number(selected->header.number);
    require_simulation_canonical_header(selected->header, canonical, hash_selected && canonical_required);
    state = chain_.store().state_at(selected->header.number);
    if (!state)
      throw RpcError(-32000, "State unavailable");
    check();
    Header cursor = selected->header;
    for (size_t i = 0; i < 256 && cursor.number > 0; ++i) {
      check();
      auto parent = chain_.store().block_by_hash(cursor.parent_hash);
      if (!parent || parent->header.number + 1 != cursor.number || parent->header.hash() != cursor.parent_hash)
        throw RpcError(-32000, "Missing simulation ancestor");
      ancestors.emplace(parent->header.number, parent->header.hash());
      cursor = parent->header;
    }
  }
  const bool legacy = args.contains("gasPrice"), has_cap = args.contains("maxFeePerGas"),
             has_tip = args.contains("maxPriorityFeePerGas");
  const bool needs_tip = !legacy && (!has_tip || revision < EvmRevision::Paris);
  const Int default_tip = needs_tip ? suggested_tip(chain_.tip_header()) : Int(0);
  check();
  Json overrides = p.size() == 3 ? p[2] : Json(nullptr);
  return [args = std::move(args), header = std::move(selected->header), state = std::move(state),
          ancestors = std::move(ancestors), pending = std::move(pending), overrides = std::move(overrides), limits,
          check, revision, chain_id, default_tip, legacy, has_cap, has_tip]() mutable -> Json {
    check();
    if (pending) {
      auto candidate = pending();
      header = std::move(candidate.first);
      state = std::move(candidate.second);
    }
    check();
    if (state->root() != header.state_root)
      throw RpcError(-32000, "Selected block and state do not match");
    check();
    access_overrides(*state, overrides, limits, check);
    check();
    const auto sender = args["from"].get<std::string>();
    if (!args.contains("nonce"))
      args["nonce"] = quantity(static_cast<const State&>(*state).get(sender).nonce);
    const Int base = revision >= EvmRevision::Paris ? header.base_fee.value_or(Int(0)) : Int(0);
    if (legacy) {
      if (revision >= EvmRevision::Paris && quantity(args["gasPrice"]) == 0)
        throw RpcError(-32602, "gasPrice must be nonzero after London");
      args["type"] = args.contains("accessList") ? "0x1" : "0x0";
    } else if (revision >= EvmRevision::Paris) {
      if (has_cap && has_tip && quantity(args["maxFeePerGas"]) == 0)
        throw RpcError(-32602, "maxFeePerGas must be nonzero");
      const Int tip = has_tip ? quantity(args["maxPriorityFeePerGas"]) : default_tip,
                cap = has_cap ? quantity(args["maxFeePerGas"]) : Int(tip + 2 * base);
      if (tip < 0 || cap < tip || cap >= (Int(1) << 256))
        throw RpcError(-32602, "Invalid dynamic fee caps");
      args["maxPriorityFeePerGas"] = quantity(tip);
      args["maxFeePerGas"] = quantity(cap);
      args["type"] = "0x2";
    } else {
      if (has_cap || has_tip)
        throw RpcError(-32602, "Dynamic fees unavailable before London");
      args["gasPrice"] = quantity(default_tip);
      args["type"] = args.contains("accessList") ? "0x1" : "0x0";
    }
    const Int limit = std::min(header.gas_limit, args.contains("gas") ? quantity(args["gas"]) : header.gas_limit);
    const uint64_t gas = u64(limit);
    args["gas"] = quantity(limit);
    args["chainId"] = quantity(chain_id);
    const auto tx = simulation_transaction(args);
    const auto excluded_to =
        tx.to ? address(*tx.to) : create_address(sender, static_cast<const State&>(*state).get(sender).nonce);
    std::set<std::string> excluded{sender, excluded_to};
    for (unsigned i = 1; i <= 256; ++i)
      if (is_precompile(Int(i), revision))
        excluded.insert(address(hex(bytes(Int(i), 20))));
    EvmAccessListTrace initial(tx.access_list, excluded, limits.maximum_access_list_addresses,
                               limits.maximum_access_list_storage_keys);
    auto current = initial.access_list();
    for (size_t iteration = 0; iteration < limits.maximum_access_list_iterations; ++iteration) {
      check();
      args["accessList"] = access_json(current, check);
      EvmAccessListTrace trace(current, excluded, limits.maximum_access_list_addresses,
                               limits.maximum_access_list_storage_keys);
      ExecutionResult result;
      {
        rpc_timing::Span timing("access_list_round");
        result = simulate(*state, header, chain_id, args, gas, ancestors, revision, check, &trace);
      }
      check();
      auto next = trace.access_list();
      if (same_access(current, next)) {
        Json out = {{"accessList", access_json(next, check)},
                    {"gasUsed", quantity(Int(std::to_string(result.gas_used)))}};
        if (!result.success)
          out["error"] = result.error;
        check();
        return out;
      }
      current = std::move(next);
    }
    throw RpcError(-32005, "Access list convergence limit exceeded");
  };
}
std::function<Json()> Rpc::prepare_simulation(const std::string& method, const Json& p,
                                              const std::function<void()>& cancelled) {
  if (method == "eth_createAccessList")
    return prepare_access_list(p, cancelled);
  arity(p, 1, 2);
  if (!p[0].is_object())
    throw RpcError(-32602, "Expected call object");
  auto limits = simulation_limits_;
  if (limits.timeout.count() <= 0 || !limits.now)
    throw RpcError(-32602, "Invalid call simulation limits");
  auto deadline = limits.now() + limits.timeout;
  auto checkpoint = [deadline, now = limits.now, cancelled] {
    if (cancelled)
      cancelled();
    if (now() >= deadline)
      throw ExecutionCancelled("RPC simulation execution timeout");
  };
  checkpoint();
  auto args = simulation_arguments(p[0], chain_.genesis().chain_id, limits, checkpoint);
  if (args.contains("maxPriorityFeePerGas")) {
    const Int cap = args.contains("maxFeePerGas") ? quantity(args["maxFeePerGas"]) : Int(0);
    if (quantity(args["maxPriorityFeePerGas"]) > cap)
      throw RpcError(-32602, "Priority fee exceeds maximum fee");
  }
  std::optional<Block> b;
  std::optional<State> state;
  std::map<Int, Bytes> ancestors;
  std::function<std::pair<Header, State>()> pending;
  auto selector = simulation_block_selector(p.size() == 2 ? p[1] : Json("latest"), false);
  // Omitted estimates still target inclusion; explicit pending is unchanged.
  if ((p.size() == 1 && method == "eth_estimateGas") || selector.tag == "pending") {
    Int now(std::to_string(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    if (dev_mode_)
      now = development_timestamp();
    auto snapshot = chain_.pending_snapshot(coinbase_, now, checkpoint);
    b = Block{};
    b->header = std::move(snapshot.header);
    ancestors = std::move(snapshot.ancestors);
    pending = std::move(snapshot.execute);
  } else {
    b = selector.hash_selected ? chain_.store().block_by_hash(selector.hash) : block(selector.tag);
    // EIP-1898 object requests distinguish missing blocks; legacy errors stay fixed.
    if (!b)
      throw RpcError(selector.object ? -32001 : -32000, "Unknown block");
    if (selector.object)
      require_simulation_canonical_header(b->header, chain_.store().block_by_number(b->header.number),
                                          selector.canonical_required);
    state = chain_.store().state_at(b->header.number);
    if (!state)
      throw RpcError(-32000, "State unavailable");
    if (selector.object && state->root() != b->header.state_root)
      throw RpcError(-32000, "Selected block and state do not match");
  }
  checkpoint();
  // Freeze the ancestor window before unlocking. Object selection follows the
  // selected header's parent hashes instead of mixing a later canonical suffix.
  if (!pending) {
    if (selector.object) {
      Header cursor = b->header;
      for (size_t i = 0; i < 256 && cursor.number > 0; ++i) {
        checkpoint();
        auto parent = chain_.store().block_by_hash(cursor.parent_hash);
        if (!parent || parent->header.number + 1 != cursor.number || parent->header.hash() != cursor.parent_hash)
          throw RpcError(-32000, "Missing simulation ancestor");
        ancestors.emplace(parent->header.number, parent->header.hash());
        cursor = parent->header;
      }
    } else
      for (Int n = std::max(Int(0), Int(b->header.number - 256)); n < b->header.number; ++n) {
        checkpoint();
        auto ancestor = chain_.store().block_by_number(n);
        if (!ancestor)
          throw RpcError(-32000, "Missing simulation ancestor");
        ancestors.emplace(n, ancestor->header.hash());
      }
  }
  auto chain_id = chain_.genesis().chain_id;
  auto revision = chain_.genesis().evm_revision;
  return [method, args = std::move(args), b = std::move(b), state = std::move(state), ancestors = std::move(ancestors),
          chain_id, revision, checkpoint, pending = std::move(pending)]() mutable -> Json {
    checkpoint();
    if (pending) {
      auto candidate = pending();
      b->header = std::move(candidate.first);
      state = std::move(candidate.second);
    }
    Int requested = quantity(args.value("gas", Json(quantity(b->header.gas_limit))));
    // Geth treats sub-intrinsic gas as an unspecified estimate hint. Calls and
    // signed admission still enforce their actual gas budget.
    Int limit = method == "eth_estimateGas" && requested < 21000 ? b->header.gas_limit
                                                                 : std::min(b->header.gas_limit, requested);
    if (method == "eth_estimateGas") {
      auto tx = simulation_transaction(args);
      Int cap = 0;
      // Omitted/zero fees are simulation requests, not an invented wallet fee budget.
      if (args.contains("maxFeePerGas") && !args["maxFeePerGas"].is_null())
        cap = quantity(args["maxFeePerGas"]);
      else if (args.contains("gasPrice") && !args["gasPrice"].is_null())
        cap = quantity(args["gasPrice"]);
      if (cap > 0) {
        auto sender = address(args.value("from", std::string("0x0000000000000000000000000000000000000000")));
        Int balance = static_cast<const State&>(*state).get(sender).balance;
        if (tx.value >= balance)
          throw RpcError(-32000, "Insufficient funds for gas and value");
        limit = std::min(limit, Int((balance - tx.value) / cap));
        if (limit < std::max(transaction_intrinsic_gas(tx, revision), transaction_floor_gas(tx, revision)))
          throw RpcError(-32000, "Gas required exceeds available funds or gas limit");
      }
    }
    // Opt-in phase measurements separate the estimator's verified probes.
    // Preserve their order, budgets, cancellation and return values.
    auto probe = [&](const char* phase, uint64_t gas) {
      rpc_timing::Span timing(phase);
      return simulate(*state, b->header, chain_id, args, gas, ancestors, revision, checkpoint);
    };
    uint64_t high = u64(limit);
    auto result = probe(method == "eth_call" ? "call_initial" : "estimate_initial", high);
    if (!result.success)
      throw RpcError(3, "Execution failed: " + result.error, hex(result.return_data));
    if (method == "eth_call")
      return hex(result.return_data);
    auto tx = simulation_transaction(args);
    uint64_t low = u64(std::max(transaction_intrinsic_gas(tx, revision), transaction_floor_gas(tx, revision))) - 1;
    // A measured budget is returned only after a successful verification.
    // Nested EIP-150 calls can need headroom above their actual consumption.
    if (result.gas_used > low && result.gas_used < high) {
      auto trial = probe("estimate_measured", result.gas_used);
      if (trial.success)
        return quantity(Int(std::to_string(result.gas_used)));
      low = result.gas_used;
    }
    // Try a headroom candidate, but never exceed the caller/balance/block cap.
    // Use arbitrary-precision arithmetic before converting back to uint64.
    Int optimistic = Int(std::to_string(result.gas_used)) + 2300;
    // One forwarding allowance per observed CALL/CREATE layer avoids starting
    // far below nested EIP-150 headroom. This is only a probe: successful
    // execution, caller/balance/block cap and the same binary fallback govern it.
    for (unsigned level = 0; level < std::max(1u, result.max_call_depth) && optimistic < Int(std::to_string(high));
         ++level)
      optimistic = (optimistic * 64 + 62) / 63;
    if (optimistic > Int(std::to_string(low)) && optimistic < Int(std::to_string(high))) {
      auto gas = u64(optimistic);
      auto trial = probe("estimate_headroom", gas);
      if (trial.success) {
        high = gas;
        // With several forwarding layers the successful depth allowance often
        // lies close to the required budget. Tighten once near that upper bound,
        // then retain the ordinary binary fallback and verified-success invariant.
        if (result.max_call_depth > 1 && high - low > 1 &&
            Int(std::to_string(high - low)) * 1000 > Int(std::to_string(high)) * 15) {
          // If this near-upper probe fails, leave an interval already within
          // the accepted quote tolerance instead of spending another full EVM
          // execution just to bisect a slightly wider interval. A successful
          // probe still tightens high and retains the ordinary verified search.
          auto tolerance = u64(Int(std::to_string(high)) * 15 / 1000);
          auto near = high - std::max(uint64_t(1), std::min((high - low) / 4, tolerance));
          auto verified = probe("estimate_near", near);
          if (verified.success)
            high = near;
          else
            low = near;
        }
      } else
        low = gas;
    }
    // Stop with a verified successful upper bound once the search interval is
    // within 1.5% of the quote. An RPC estimate need not be the exact minimum.
    while (high - low > 1) {
      if (Int(std::to_string(high - low)) * 1000 <= Int(std::to_string(high)) * 15)
        break;
      auto mid = low + (high - low) / 2;
      auto trial = probe("estimate_binary", mid);
      if (trial.success)
        high = mid;
      else
        low = mid;
    }
    return quantity(Int(std::to_string(high)));
  };
}
Json Rpc::one(const Json& request, const std::function<void()>& cancelled) {
  if (!request.is_object() || request.value("jsonrpc", Json()) != "2.0" || !request.contains("method") ||
      !request["method"].is_string())
    return error_response(nullptr, -32600, "Invalid Request");
  bool notification = !request.contains("id");
  Json id = request.value("id", Json(nullptr));
  if (!id.is_null() && !id.is_string() && !id.is_number_integer())
    return error_response(nullptr, -32600, "Invalid Request ID");
  Json response;
  try {
    auto params = request.value("params", Json::array());
    if (!params.is_array())
      throw RpcError(-32602, "Expected positional parameters");
    if (cancelled)
      cancelled();
    auto lock_started = rpc_timing::Clock::now();
    std::unique_lock lock(mutex_);
    rpc_timing::record("rpc_lock", lock_started, rpc_timing::request);
    auto method = request["method"].get<std::string>();
    Json result;
    if (method == "nano_altairReceive" || method == "nano_altairStatus" || method == "nano_altairSubmit" ||
        method == "nano_altairJob" || method == "nano_altairCancel" || method == "nano_altairForget" ||
        method == "nano_altairJobs" || method == "nano_altairRotateSession" || method == "nano_altairBlock" ||
        method == "nano_altairInventory" || method == "nano_altairVote" || method == "nano_altairVoteInventory") {
      if (!altair_)
        throw RpcError(-32601, "Method not found");
      const auto count = method == "nano_altairStatus" || method == "nano_altairJobs" ? 1
                         : method == "nano_altairReceive" || method == "nano_altairRotateSession" ||
                                 method == "nano_altairBlock" || method == "nano_altairVote"
                             ? 2
                         : method == "nano_altairSubmit" ? 4
                                                         : 3;
      arity(params, count, count);
      if (!token_matches(network_token_, params[0]))
        throw RpcError(-32001, "Unauthorized Altair request");
      uint64_t sequence = 0;
      if (count >= 3) {
        if (!params[1].is_string() || !params[2].is_string())
          throw RpcError(-32602, "Expected session and sequence");
        sequence = u64(quantity(params[2]));
        if (!sequence || quantity(Int(std::to_string(sequence))) != params[2].get<std::string>())
          throw RpcError(-32602, "Invalid admission sequence");
      }
      auto service = altair_;
      lock.unlock();
      if (method == "nano_altairStatus")
        result = service->status();
      else if (method == "nano_altairJobs")
        result = service->jobs();
      else if (method == "nano_altairVote")
        result = service->block(params[1].get<std::string>(), true);
      else if (method == "nano_altairVoteInventory")
        result = service->inventory(params[1].get<std::string>(), sequence, true);
      else if (method == "nano_altairBlock")
        result = service->block(params[1].get<std::string>());
      else if (method == "nano_altairInventory")
        result = service->inventory(params[1].get<std::string>(), sequence);
      else if (method == "nano_altairRotateSession")
        result = service->rotate(params[1].get<std::string>());
      else if (method == "nano_altairReceive")
        result = service->receive(params[1].get_ref<const std::string&>(), cancelled);
      else if (method == "nano_altairSubmit")
        result = service->submit(params[1].get<std::string>(), sequence, params[3]);
      else
        result = service->job(params[1].get<std::string>(), sequence, method == "nano_altairCancel",
                              method == "nano_altairForget");
    } else if (method == "nano_bellatrixReceive" || method == "nano_bellatrixStatus" ||
               method == "nano_bellatrixSubmit" || method == "nano_bellatrixJob" || method == "nano_bellatrixCancel" ||
               method == "nano_bellatrixForget" || method == "nano_bellatrixJobs" ||
               method == "nano_bellatrixRotateSession" || method == "nano_bellatrixBlock" ||
               method == "nano_bellatrixInventory" || method == "nano_bellatrixVote" ||
               method == "nano_bellatrixVoteInventory" || method == "nano_bellatrixSlashing" ||
               method == "nano_bellatrixSlashingInventory" || method == "nano_bellatrixExit" ||
               method == "nano_bellatrixExitInventory") {
      if (!bellatrix_)
        throw RpcError(-32601, "Method not found");
      const auto count = method == "nano_bellatrixStatus" || method == "nano_bellatrixJobs" ? 1
                         : method == "nano_bellatrixReceive" || method == "nano_bellatrixRotateSession" ||
                                 method == "nano_bellatrixBlock" || method == "nano_bellatrixVote" ||
                                 method == "nano_bellatrixSlashing" || method == "nano_bellatrixExit"
                             ? 2
                         : method == "nano_bellatrixSubmit" ? 4
                                                            : 3;
      arity(params, count, count);
      if (!token_matches(network_token_, params[0]))
        throw RpcError(-32001, "Unauthorized Bellatrix request");
      uint64_t sequence = 0;
      if (count >= 3) {
        if (!params[1].is_string() || !params[2].is_string())
          throw RpcError(-32602, "Expected session and sequence");
        sequence = u64(quantity(params[2]));
        if (!sequence || quantity(Int(std::to_string(sequence))) != params[2].get<std::string>())
          throw RpcError(-32602, "Invalid admission sequence");
      }
      auto service = bellatrix_;
      lock.unlock();
      if (method == "nano_bellatrixStatus")
        result = service->status();
      else if (method == "nano_bellatrixJobs")
        result = service->jobs();
      else if (method == "nano_bellatrixExit")
        result = service->exit(params[1].get<std::string>());
      else if (method == "nano_bellatrixExitInventory")
        result = service->exit_inventory(params[1].get<std::string>(), sequence);
      else if (method == "nano_bellatrixSlashing")
        result = service->block(params[1].get<std::string>(), false, true);
      else if (method == "nano_bellatrixSlashingInventory")
        result = service->inventory(params[1].get<std::string>(), sequence, false, true);
      else if (method == "nano_bellatrixVote")
        result = service->block(params[1].get<std::string>(), true);
      else if (method == "nano_bellatrixVoteInventory")
        result = service->inventory(params[1].get<std::string>(), sequence, true);
      else if (method == "nano_bellatrixBlock")
        result = service->block(params[1].get<std::string>());
      else if (method == "nano_bellatrixInventory")
        result = service->inventory(params[1].get<std::string>(), sequence);
      else if (method == "nano_bellatrixRotateSession")
        result = service->rotate(params[1].get<std::string>());
      else if (method == "nano_bellatrixReceive")
        result = service->receive(params[1].get_ref<const std::string&>(), cancelled);
      else if (method == "nano_bellatrixSubmit")
        result = service->submit(params[1].get<std::string>(), sequence, params[3]);
      else
        result = service->job(params[1].get<std::string>(), sequence, method == "nano_bellatrixCancel",
                              method == "nano_bellatrixForget");
    } else if (method == "nano_capellaStatus" || method == "nano_capellaSubmit" || method == "nano_capellaJob" ||
               method == "nano_capellaCancel" || method == "nano_capellaForget" || method == "nano_capellaJobs" ||
               method == "nano_capellaRotateSession" || method == "nano_capellaExport" ||
               method == "nano_capellaCatalogGeneration" || method == "nano_capellaCatalogAcquire" ||
               method == "nano_capellaCatalogRelease" || method == "nano_capellaCatalogOpen" ||
               method == "nano_capellaCatalogSeek" || method == "nano_capellaCatalogPage" ||
               method == "nano_capellaCatalogClose") {
      if (!capella_ || !capella_->reactor || !capella_->clock)
        throw RpcError(-32601, "Method not found");
      const size_t count =
          method == "nano_capellaCatalogAcquire"                           ? 4
          : method == "nano_capellaCatalogRelease"                         ? 3
          : method == "nano_capellaCatalogGeneration"                      ? 1
          : method == "nano_capellaStatus" || method == "nano_capellaJobs" ? 1
          : method == "nano_capellaRotateSession" || method == "nano_capellaCatalogOpen" ||
                  method == "nano_capellaCatalogClose"
              ? 2
          : method == "nano_capellaSubmit" || method == "nano_capellaCatalogSeek" || method == "nano_capellaCatalogPage"
              ? 4
              : 3;
      arity(params, count, count);
      if (!token_matches(network_token_, params[0]))
        throw RpcError(-32001, "Unauthorized Capella request");
      auto runtime = capella_;
      lock.unlock();
      if (cancelled)
        cancelled();
      if (!runtime->clock->healthy())
        throw RpcError(-32603, "Capella clock unavailable");
      auto root = [](const Json& value) {
        if (!value.is_string())
          throw RpcError(-32602, "Expected Capella root");
        const auto text = value.get<std::string>();
        const auto bytes = unhex(text);
        if (bytes.size() != 32 || hex(bytes) != text)
          throw RpcError(-32602, "Invalid Capella root");
        ConsensusRoot id{};
        std::copy(bytes.begin(), bytes.end(), id.begin());
        return id;
      };
      auto positive = [](const Json& value) {
        const auto n = u64(quantity(value));
        if (!n || !value.is_string() || quantity(Int(std::to_string(n))) != value.get<std::string>())
          throw RpcError(-32602, "Invalid Capella quantity");
        return n;
      };
      if (method == "nano_capellaStatus") {
        result = runtime->reactor->network_identity();
        result.update(runtime->reactor->relay_head(cancelled));
        result["syncAdmission"] = runtime->reactor->sync_admission_stats();
        result["clockHealthy"] = true;
        result["validatorHealthy"] = runtime->validator ? Json(runtime->validator->healthy()) : Json(nullptr);
        result["networkProtocolActive"] = runtime->network.value("enabled", false) ? Json(nullptr) : Json(false);
        result["networkAdmissionEnabled"] = runtime->network.value("enabled", false);
        result["capellaRelay"] = runtime->network;
        result["executionBound"] = runtime->reactor->execution_bound();
        if (runtime->admission)
          result.update(runtime->admission->capacities());
        result["admissionSession"] = runtime->admission ? runtime->admission->receipts().at("session") : Json(nullptr);
      } else if (method == "nano_capellaExport")
        result = runtime->reactor->export_message(params[1].get<std::string>(), root(params[2]),
                                                  (16 * 1024 * 1024 - 4096) / 2, {}, cancelled);
      else if (method == "nano_capellaCatalogGeneration" || method == "nano_capellaCatalogAcquire" ||
               method == "nano_capellaCatalogRelease" || method == "nano_capellaCatalogOpen" ||
               method == "nano_capellaCatalogSeek" || method == "nano_capellaCatalogPage" ||
               method == "nano_capellaCatalogClose") {
        if (!runtime->catalogs)
          throw RpcError(-32601, "Capella catalogs unavailable");
        // All holders of this private bearer token form one administrative principal.
        const std::string principal = "capella-private-daemon";
        if (method == "nano_capellaCatalogGeneration")
          result = runtime->catalogs->generation();
        else if (method == "nano_capellaCatalogAcquire")
          result = {{"handle",
                     runtime->catalogs->acquire(principal, params[2].get<std::string>(), params[3].get<std::string>(),
                                                params[1].get<std::string>(), cancelled)}};
        else if (method == "nano_capellaCatalogRelease") {
          runtime->catalogs->release(principal, params[1].get<std::string>(), params[2].get<std::string>());
          result = true;
        } else if (method == "nano_capellaCatalogOpen")
          result = {{"handle", runtime->catalogs->open(principal, params[1].get<std::string>(), cancelled)}};
        else if (method == "nano_capellaCatalogClose") {
          runtime->catalogs->close(principal, params[1].get<std::string>());
          result = true;
        } else if (method == "nano_capellaCatalogSeek")
          result = runtime->catalogs->seek(principal, params[1].get<std::string>(), root(params[2]),
                                           positive(params[3]), 1024 * 1024, cancelled);
        else {
          std::optional<ConsensusRoot> cursor;
          if (!params[2].is_null())
            cursor = root(params[2]);
          result = runtime->catalogs->page(principal, params[1].get<std::string>(), cursor, positive(params[3]),
                                           1024 * 1024, cancelled);
        }
      } else {
        if (!runtime->admission)
          throw RpcError(-32601, "Capella admission unavailable");
        if (method == "nano_capellaJobs")
          result = runtime->admission->receipts();
        else if (method == "nano_capellaRotateSession")
          result = runtime->admission->rotate_session(params[1].get<std::string>());
        else if (method == "nano_capellaSubmit")
          result = runtime->admission->submit_receipt(params[1].get<std::string>(), positive(params[2]), params[3]);
        else
          result = runtime->admission->receipt(params[1].get<std::string>(), positive(params[2]),
                                               method == "nano_capellaCancel", method == "nano_capellaForget");
      }
    } else if (state_reader_method(method) || method == "eth_getProof") {
      auto read = prepare_state_read(method, params, cancelled);
      lock.unlock();
      result = read();
    } else if (method == "eth_call" || method == "eth_estimateGas" || method == "eth_createAccessList") {
      std::function<Json()> simulation;
      {
        rpc_timing::Span preparation("prepare");
        simulation = prepare_simulation(method, params, cancelled);
      }
      lock.unlock();
      rpc_timing::Span execution(method == "eth_createAccessList" ? "access_list_execute"
                                 : method == "eth_call"           ? "call_execute"
                                                                  : "estimate_execute");
      result = simulation();
    } else {
      Estimate estimate = [&](const Json& transaction) {
        auto simulation = prepare_simulation("eth_estimateGas", Json::array({transaction}), cancelled);
        lock.unlock();
        Json gas;
        try {
          gas = simulation();
        } catch (...) {
          lock.lock();
          throw;
        }
        lock.lock();
        if (cancelled)
          cancelled();
        return gas;
      };
      result = dispatch(method, params, estimate);
    }
    response = {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
  } catch (const EvmAccessListLimitExceeded& e) {
    response = error_response(id, -32005, e.what());
  } catch (const ExecutionCancelled& e) {
    response = error_response(id, -32002, e.what());
  } catch (const RpcError& e) {
    response = error_response(id, e.code, e.what(), e.data);
  } catch (const CapellaInventoryCaptureBusy&) {
    response = error_response(id, -32005, "Capella inventory capture busy");
  } catch (const Json::exception&) {
    response = error_response(id, -32602, "Invalid params");
  } catch (const std::invalid_argument& e) {
    response = error_response(id, -32602, e.what());
  } catch (const std::overflow_error& e) {
    response = error_response(id, -32602, e.what());
  } catch (const std::exception&) {
    response = error_response(id, -32603, "Internal error");
  }
  return notification ? Json(nullptr) : response;
}
Json Rpc::handle(const Json& request, const std::function<void()>& cancelled) {
  if (!request.is_array())
    return one(request, cancelled);
  if (request.empty())
    return error_response(nullptr, -32600, "Invalid Request");
  Json result = Json::array();
  for (const auto& item : request) {
    auto response = one(item, cancelled);
    if (!response.is_null())
      result.push_back(std::move(response));
  }
  return result.empty() ? Json(nullptr) : result;
}
Json Rpc::parse(const std::string& request) {
  auto value = Json::parse(request, nullptr, false);
  if (value.is_discarded())
    return error_response(nullptr, -32700, "Parse error");
  return handle(value);
}
} // namespace nano
