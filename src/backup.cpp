#include "nano/backup.hpp"
#include "nano/chain.hpp"
#include <fstream>
#include <iostream>
#include <map>
namespace nano {
namespace {
namespace fs = std::filesystem;
Json load_json(const fs::path& path) {
  std::ifstream input(path);
  if (!input)
    throw std::runtime_error("cannot open " + path.string());
  Json data;
  input >> data;
  return data;
}
Json file_hashes(const fs::path& root) {
  Json result = Json::object();
  for (const auto& entry : fs::recursive_directory_iterator(root)) {
    if (entry.is_symlink())
      throw std::runtime_error("backup contains a symbolic link: " + entry.path().string());
    if (entry.is_directory())
      continue;
    if (!entry.is_regular_file())
      throw std::runtime_error("backup contains a special file: " + entry.path().string());
    auto name = fs::relative(entry.path(), root).generic_string();
    if (name == "LOCK")
      continue;
    std::ifstream input(entry.path(), std::ios::binary);
    Bytes data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    result[name] = hex(sha256(data));
  }
  return result;
}
void write_durable(const fs::path& path, const std::string& text) {
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
      throw std::runtime_error("cannot write " + path.string());
    output << text;
    output.flush();
    if (!output)
      throw std::runtime_error("write failed " + path.string());
  }
}
Json journal_summary(const ChainStore& journal, const std::string& validator, const Genesis& genesis) {
  auto gh = genesis.block.header.hash();
  auto position = journal.voting_position(validator, genesis.chain_id, gh);
  auto vote = journal.latest_consensus_vote(validator, genesis.chain_id, gh);
  auto fence = journal.signing_fence();
  return {{"votingHeight", position ? Json(quantity(Int(std::to_string(position->height)))) : Json(nullptr)},
          {"latestVoteHeight", vote ? Json(quantity(Int(std::to_string(vote->height)))) : Json(nullptr)},
          {"signingFence", fence ? Json(quantity(Int(std::to_string(*fence)))) : Json(nullptr)}};
}
Json chain_summary(const Blockchain& chain) {
  auto audit = chain.audit();
  auto tip = chain.tip().header;
  if (chain.genesis().bft_version && quantity(audit.at("certifiedBlocks")) != tip.number)
    throw std::runtime_error("chain copy is not fully certified");
  return {
      {"tip", quantity(tip.number)}, {"tipHash", hex(tip.hash())}, {"certifiedBlocks", audit.at("certifiedBlocks")}};
}
} // namespace
// nano backup <genesis.json> <chain-db> <journal-db> <validator-address> <new-backup-dir>
int backup_command(int argc, char** argv) {
  if (argc != 7)
    throw std::invalid_argument(
        "backup requires genesis.json chain-db journal-db validator-address new-backup-directory");
  auto genesis = Genesis::from_json(load_json(argv[2]));
  const fs::path chain_path = argv[3], journal_path = argv[4], target = argv[6];
  auto validator = address(argv[5]);
  if (fs::exists(target))
    throw std::invalid_argument("backup directory already exists");
  if (fs::weakly_canonical(chain_path) == fs::weakly_canonical(journal_path))
    throw std::invalid_argument("chain and journal must be distinct databases");
  for (const auto& path : {chain_path, journal_path})
    if (!fs::is_regular_file(path / "CURRENT"))
      throw std::invalid_argument("backup requires existing databases: " + path.string());
  {
    // Writable opens take each database's RocksDB lock: a running node refuses
    // the backup instead of yielding an inconsistent pair. Both exist (checked
    // above), so the ordinary writable open initializes nothing.
    ChainStore journal(journal_path);
    Blockchain chain(chain_path, genesis);
    fs::create_directories(target);
    chain.store().checkpoint_to(target / "chain");
    journal.checkpoint_to(target / "journal");
  }
  // Describe and verify the copies, not the live databases.
  Json chain_info, journal_info;
  {
    Blockchain copy(target / "chain", genesis, ChainStore::OpenMode::ReadOnly);
    chain_info = chain_summary(copy);
  }
  {
    ChainStore copy(target / "journal", ChainStore::OpenMode::ReadOnly);
    journal_info = journal_summary(copy, validator, genesis);
  }
  chain_info["files"] = file_hashes(target / "chain");
  journal_info["files"] = file_hashes(target / "journal");
  Json manifest = {{"format", "nano/validator-backup/v1"},
                   {"chainId", quantity(genesis.chain_id)},
                   {"genesisHash", hex(genesis.block.header.hash())},
                   {"validator", validator},
                   {"chain", chain_info},
                   {"journal", journal_info}};
  write_durable(target / "manifest.json", manifest.dump(2) + "\n");
  Json receipt = manifest;
  receipt["chain"].erase("files");
  receipt["journal"].erase("files");
  receipt["event"] = "backup-created";
  receipt["directory"] = target.string();
  std::cout << receipt.dump(2) << "\n";
  return 0;
}
// nano restore <genesis.json> <backup-dir> <new-chain-db> <new-journal-db> <network-height>
// network-height: the highest certified height the operator observes on the
// live network now, with every other copy of this validator key stopped.
int restore_command(int argc, char** argv) {
  if (argc != 7)
    throw std::invalid_argument(
        "restore requires genesis.json backup-directory new-chain-db new-journal-db network-height");
  auto genesis = Genesis::from_json(load_json(argv[2]));
  const fs::path source = argv[3], chain_path = argv[4], journal_path = argv[5];
  auto network_height = u64(quantity(Json(std::string(argv[6]))));
  if (fs::exists(chain_path) || fs::exists(journal_path))
    throw std::invalid_argument("restore targets must not exist");
  auto manifest = load_json(source / "manifest.json");
  if (manifest.value("format", "") != "nano/validator-backup/v1")
    throw std::invalid_argument("unsupported backup format");
  if (quantity(manifest.at("chainId")) != genesis.chain_id ||
      unhex(manifest.at("genesisHash")) != genesis.block.header.hash())
    throw std::invalid_argument("backup belongs to another chain");
  for (const char* part : {"chain", "journal"})
    if (file_hashes(source / part) != manifest.at(part).at("files"))
      throw std::invalid_argument(std::string("backup ") + part + " files differ from manifest");
  auto backup_tip = u64(quantity(manifest.at("chain").at("tip")));
  const auto& latest = manifest.at("journal").at("latestVoteHeight");
  if (network_height < backup_tip || (!latest.is_null() && network_height + 1 < u64(quantity(latest))))
    throw std::invalid_argument("network height is below the backup; check the live network before restoring");
  // Build, fence and verify both databases in staging directories; publish
  // only complete, fenced copies. The journal is published first: if the
  // process stops before the chain is published, a node started on these
  // paths copies the journal fence into its new chain database (BftReactor).
  auto staging = [](const fs::path& path) {
    auto s = path;
    s += ".restoring";
    return s;
  };
  const auto chain_stage = staging(chain_path), journal_stage = staging(journal_path);
  if (fs::exists(chain_stage) || fs::exists(journal_stage))
    throw std::invalid_argument("an interrupted restore left " + chain_stage.string() + " or " +
                                journal_stage.string() + "; inspect and delete them, then retry");
  for (const auto& path : {chain_path, journal_path})
    if (path.has_parent_path())
      fs::create_directories(path.parent_path());
  fs::copy(source / "chain", chain_stage, fs::copy_options::recursive);
  fs::copy(source / "journal", journal_stage, fs::copy_options::recursive);
  // Any copy of this key may have signed up to network_height+1 (the first
  // uncertified height). Fence both databases past it: the node must sync
  // beyond that height before it can sign again.
  const uint64_t fence = network_height + 1;
  {
    ChainStore store(chain_stage, ChainStore::OpenMode::ReadWriteExisting);
    store.raise_signing_fence(fence);
  }
  {
    ChainStore store(journal_stage, ChainStore::OpenMode::ReadWriteExisting);
    store.raise_signing_fence(fence);
  }
  Json chain_info, journal_info;
  auto validator = address(manifest.at("validator").get<std::string>());
  {
    Blockchain chain(chain_stage, genesis, ChainStore::OpenMode::ReadOnly);
    chain_info = chain_summary(chain);
  }
  {
    ChainStore journal(journal_stage, ChainStore::OpenMode::ReadOnly);
    journal_info = journal_summary(journal, validator, genesis);
    if (journal.signing_fence() != fence)
      throw std::runtime_error("journal fence not durable");
  }
  {
    ChainStore store(chain_stage, ChainStore::OpenMode::ReadOnly);
    if (store.signing_fence() != fence)
      throw std::runtime_error("chain fence not durable");
  }
  fs::rename(journal_stage, journal_path);
  fs::rename(chain_stage, chain_path);
  if (chain_info.at("tipHash") != manifest.at("chain").at("tipHash"))
    throw std::runtime_error("restored chain differs from backup");
  std::cout
      << Json{{"event", "restore-completed"},
              {"validator", validator},
              {"chain", chain_info},
              {"journal", journal_info},
              {"signingFence", quantity(Int(std::to_string(fence)))},
              {"note",
               "the node will not vote or sign blocks at or below signingFence; sync past it before expecting signatures"}}
             .dump(2)
      << "\n";
  return 0;
}
} // namespace nano
