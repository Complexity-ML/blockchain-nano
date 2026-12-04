#include "nano/chain.hpp"
#include "nano/finality.hpp"
namespace nano {
namespace {
constexpr const char* proof_type = "nano-bft-finality";
const std::string conflict_message = "BFT finality halted: conflicting commit certificate recorded";
} // namespace

VotingSet Blockchain::voting_set_after_locked(const Int& height) const {
  if (height < 0 || height > tip_.header.number)
    throw std::invalid_argument("validator set height outside canonical chain");
  if (height == tip_.header.number)
    return voting_set(pos_);
  auto saved = store_.consensus_at(height);
  if (!saved)
    throw std::runtime_error("persisted validator registry unavailable");
  return voting_set(ProofOfStake::from_json(*saved));
}

// The stored tip certificate is re-verified on open against the registry the
// node itself persisted for the parent, not against the set recorded inside the
// certificate. Earlier heights are covered by `nano audit`.
void Blockchain::verify_tip_certificate_locked() const {
  if (!genesis_.bft_version || tip_.header.number == 0)
    return;
  auto certificate = store_.certificate_at(tip_.header.number);
  if (!certificate)
    throw std::runtime_error("BFT chain tip lacks certificate");
  auto parent = voting_set_after_locked(tip_.header.number - 1);
  if (voting_set_hash(parent) != voting_set_hash(certificate->validators) ||
      !verify_commit_certificate(certificate->votes, parent, u64(tip_.header.number), certificate->round,
                                 tip_.header.hash(), genesis_.chain_id, genesis_.block.header.hash()))
    throw std::runtime_error("BFT tip certificate does not verify against the parent validator set");
}

void Blockchain::record_finality_conflict_locked(const Block& block, uint64_t round,
                                                 const std::vector<FinalityVote>& votes) {
  auto canonical = store_.block_by_number(block.header.number);
  Json encoded = Json::array();
  for (const auto& vote : votes)
    encoded.push_back(encode_vote_message(vote, genesis_.chain_id, genesis_.block.header.hash()));
  Json conflict = {{"version", 1},
                   {"height", quantity(block.header.number)},
                   {"canonicalHash", canonical ? Json(hex(canonical->header.hash())) : Json(nullptr)},
                   {"conflictingHash", hex(block.header.hash())},
                   {"round", quantity(Int(std::to_string(round)))},
                   {"votes", std::move(encoded)}};
  store_.record_finality_conflict(conflict);
  finality_halted_ = true;
  emit("finalityConflict", conflict);
}

std::optional<Json> Blockchain::finality_conflict() const {
  std::lock_guard lock(mutex_);
  return store_.finality_conflict();
}

Json Blockchain::finality_proof(const std::optional<Int>& height) const {
  std::lock_guard lock(mutex_);
  if (!genesis_.bft_version)
    throw std::invalid_argument("finality proofs require a BFT genesis");
  if (finality_halted_)
    throw std::runtime_error(conflict_message);
  const Int at = height.value_or(tip_.header.number);
  if (at < 0 || at > tip_.header.number)
    throw std::invalid_argument("height is not finalized");
  auto block = store_.block_by_number(at);
  if (!block)
    throw std::runtime_error("canonical block missing");
  Json result = {{"version", 1},
                 {"type", proof_type},
                 {"chainId", quantity(genesis_.chain_id)},
                 {"genesisHash", hex(genesis_.block.header.hash())},
                 {"height", quantity(at)},
                 {"blockHash", hex(block->header.hash())},
                 {"parentHash", hex(block->header.parent_hash)},
                 {"stateRoot", hex(block->header.state_root)},
                 {"finalizedHeight", quantity(tip_.header.number)}};
  if (at == 0) {
    // Genesis is final by configuration; there is no certificate to verify.
    result["round"] = nullptr;
    result["validatorSetHash"] = nullptr;
    result["certificate"] = nullptr;
    return result;
  }
  auto certificate = store_.certificate_at(at);
  if (!certificate)
    throw std::runtime_error("canonical BFT block lacks certificate");
  Json votes = Json::array();
  for (const auto& vote : certificate->votes)
    votes.push_back(encode_vote_message(vote, genesis_.chain_id, genesis_.block.header.hash()));
  result["round"] = quantity(Int(std::to_string(certificate->round)));
  result["validatorSetHash"] = hex(voting_set_hash(certificate->validators));
  result["certificate"] = {{"version", 1}, {"round", result["round"]}, {"votes", std::move(votes)}};
  return result;
}

Json Blockchain::verify_finality_proof(const Json& proof) const {
  std::lock_guard lock(mutex_);
  if (!genesis_.bft_version)
    throw std::invalid_argument("finality proofs require a BFT genesis");
  auto text = [&](const char* key) -> const std::string& {
    if (!proof.is_object() || !proof.contains(key) || !proof.at(key).is_string())
      throw std::invalid_argument(std::string("finality proof field missing: ") + key);
    return proof.at(key).get_ref<const std::string&>();
  };
  if (!proof.is_object() || !proof.contains("version") || proof.at("version") != 1 || text("type") != proof_type)
    throw std::invalid_argument("unsupported finality proof version");
  // Domain: the proof must belong to this network.
  if (quantity(Json(text("chainId"))) != genesis_.chain_id)
    throw std::invalid_argument("finality proof chainId differs from genesis");
  if (text("genesisHash") != hex(genesis_.block.header.hash()))
    throw std::invalid_argument("finality proof genesis differs from configuration");
  const Int height = quantity(Json(text("height")));
  const auto& block_hash = text("blockHash");
  if (height < 1)
    throw std::invalid_argument("genesis needs no certificate; compare genesisHash instead");
  if (height > tip_.header.number)
    throw std::invalid_argument("finality proof height is above the local finalized tip; sync first");
  const auto& certificate = proof.at("certificate");
  if (!certificate.is_object() || certificate.size() != 3 || certificate.value("version", 0) != 1 ||
      !certificate.at("round").is_string() || !certificate.at("votes").is_array() || certificate.at("votes").empty())
    throw std::invalid_argument("invalid finality certificate envelope");
  const auto round = u64(quantity(certificate.at("round")));
  if (quantity(Int(std::to_string(round))) != certificate.at("round").get_ref<const std::string&>() ||
      text("round") != certificate.at("round").get_ref<const std::string&>())
    throw std::invalid_argument("noncanonical finality round");
  // Weights come only from the registry this node authenticated for the parent.
  auto validators = voting_set_after_locked(height - 1);
  if (text("validatorSetHash") != hex(voting_set_hash(validators)))
    throw std::invalid_argument("finality proof validator set differs from the authenticated parent set");
  if (certificate.at("votes").size() > validators.size())
    throw std::invalid_argument("too many certificate votes");
  std::vector<FinalityVote> votes;
  for (const auto& encoded : certificate.at("votes")) {
    if (!encoded.is_string())
      throw std::invalid_argument("certificate vote must be a wire string");
    votes.push_back(decode_vote_message(encoded.get_ref<const std::string&>(), validators, genesis_.chain_id,
                                        genesis_.block.header.hash(), u64(height), round));
  }
  if (!verify_commit_certificate(votes, validators, u64(height), round, unhex(block_hash), genesis_.chain_id,
                                 genesis_.block.header.hash()))
    throw std::invalid_argument("finality certificate lacks a valid two-thirds quorum");
  auto canonical = store_.block_by_number(height);
  if (!canonical)
    throw std::runtime_error("canonical block missing");
  const bool matches = hex(canonical->header.hash()) == block_hash;
  // The certificate signs only blockHash. Header fields carried by the proof are
  // authenticated by comparison with the canonical header that hashes to it; a
  // conflicting block's fields cannot be bound without its full header.
  if (matches && (text("parentHash") != hex(canonical->header.parent_hash) ||
                  text("stateRoot") != hex(canonical->header.state_root)))
    throw std::invalid_argument("finality proof header fields differ from the certified block");
  return {{"valid", true},
          {"headerFieldsVerified", matches},
          {"canonical", matches},
          {"conflict", !matches},
          {"height", quantity(height)},
          {"blockHash", block_hash},
          {"canonicalHash", hex(canonical->header.hash())},
          {"finalityHalted", finality_halted_}};
}
} // namespace nano
