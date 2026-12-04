#include "nano/consensus_committee.hpp"
#include "nano/consensus_bls.hpp"
#include <set>
namespace nano {
ConsensusCommittee::ConsensusCommittee(std::span<const ConsensusCommitteeMember> members,
                                       const ConsensusBytes4& deposit_version, const ConsensusRoot& duty_domain)
    : domain_(duty_domain) {
  if (members.empty())
    throw std::invalid_argument("empty consensus committee");
  std::set<std::array<uint8_t, 48>> keys;
  for (const auto& member : members) {
    if (member.effective_weight == 0)
      throw std::invalid_argument("zero committee weight");
    if (members_.contains(member.validator_index))
      throw std::invalid_argument("duplicate committee index");
    if (!keys.insert(member.possession_message.public_key).second)
      throw std::invalid_argument("duplicate committee key");
    if (!verify_consensus_deposit_signature(member.possession_message, member.possession_signature, deposit_version))
      throw std::invalid_argument("invalid committee possession proof");
    const auto& key = member.possession_message.public_key;
    members_.emplace(member.validator_index, Member{Bytes(key.begin(), key.end()), member.effective_weight});
    total_weight_ += Int(std::to_string(member.effective_weight));
  }
}
bool ConsensusCommittee::same_validator_key(uint64_t index, const ConsensusCommittee& other) const {
  auto a = members_.find(index), b = other.members_.find(index);
  return a != members_.end() && b != other.members_.end() && a->second.public_key == b->second.public_key;
}
bool ConsensusCommittee::matches_validator_key(uint64_t index, std::span<const uint8_t> key) const {
  auto found = members_.find(index);
  return found != members_.end() && std::ranges::equal(found->second.public_key, key);
}
std::optional<ConsensusParticipation> ConsensusCommittee::verify(std::span<const uint64_t> indices,
                                                                 const ConsensusRoot& object_root,
                                                                 std::span<const uint8_t> signature) const {
  return verify(indices, object_root, signature, {});
}
std::optional<ConsensusParticipation> ConsensusCommittee::verify(std::span<const uint64_t> indices,
                                                                 const ConsensusRoot& object_root,
                                                                 std::span<const uint8_t> signature,
                                                                 const std::function<void()>& checkpoint) const {
  if (checkpoint)
    checkpoint();
  if (indices.empty() || indices.size() > members_.size() || signature.size() != 96)
    return std::nullopt;
  std::vector<Bytes> keys;
  keys.reserve(indices.size());
  Int signed_weight = 0;
  for (size_t i = 0; i < indices.size(); ++i) {
    if (checkpoint)
      checkpoint();
    if (i && indices[i] <= indices[i - 1])
      return std::nullopt;
    auto found = members_.find(indices[i]);
    if (found == members_.end())
      return std::nullopt;
    keys.push_back(found->second.public_key);
    signed_weight += Int(std::to_string(found->second.weight));
  }
  auto root = consensus_signing_root(object_root, domain_);
  if (checkpoint)
    checkpoint();
  const auto valid = verify_consensus_bls_fast_aggregate(keys, root, signature);
  if (checkpoint)
    checkpoint();
  if (!valid)
    return std::nullopt;
  return ConsensusParticipation{signed_weight, total_weight_, indices.size()};
}
} // namespace nano
