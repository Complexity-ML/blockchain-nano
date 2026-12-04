#pragma once
#include "consensus_round.hpp"
#include <set>
#include <tuple>
namespace nano {
// Serial reactor. RPC serializes calls; the relay carries only public messages.
class BftReactor {
  Blockchain& chain_;
  ChainStore journal_;
  Bytes key_;
  std::string signer_;
  std::unique_ptr<ConsensusRound> round_;
  // Equivocation slots (height, round, step, validator) already handed to the
  // evidence store by this process; replays of a known conflict do no work.
  std::set<std::tuple<uint64_t, uint64_t, unsigned, std::string>> recorded_equivocations_;
  Bytes parent_;
  std::vector<std::string> outbound_;
  std::set<std::pair<unsigned, std::string>> outbound_slots_;
  Json previous_ = nullptr;
  std::optional<Block> previous_proposal_;
  void remember_vote(const FinalityVote& vote);
  void ensure_round(ConsensusRound::Clock::time_point now);
  void record_equivocations();

 public:
  BftReactor(Blockchain& chain, const std::filesystem::path& journal, Bytes key);
  void tick(ConsensusRound::Clock::time_point now, const Int& wall);
  Json snapshot() const;
  Json snapshot_page(bool previous = false, bool hashes = false) const;
  Json proposal_fragment(const Bytes& block_hash, const Bytes& transaction_hash, uint64_t offset) const;
  void validate_manifest(const Json& message, ConsensusRound::Clock::time_point now);
  void receive(const Json& message, ConsensusRound::Clock::time_point now, const Int& wall);
  // Durable double-vote evidence captured by this reactor, ready for reportDoubleVote.
  std::vector<Json> double_vote_evidence(size_t limit = 1024) const;
  static constexpr size_t evidence_capacity = 1024;
};
} // namespace nano
