#pragma once
#include "finality.hpp"
namespace nano {
// Double-vote evidence: two votes signed by one validator for the same
// height/round/step with different targets. Encoded for NanoStaking.reportDoubleVote.
struct DoubleVoteEvidence {
  FinalityVote first, second;
};
// Throws unless both votes verify under the domain and form a real equivocation.
void check_double_vote(const DoubleVoteEvidence& evidence, const Int& chain_id, const Bytes& genesis_hash);
// ABI tuple (uint64,uint64,uint8,bytes32,bytes32,bool,address,bytes) for one vote.
Bytes encode_vote_tuple(const FinalityVote& vote);
// Complete calldata for reportDoubleVote(Vote,Vote), selector 0xa1b62cbf.
Bytes encode_double_vote_report(const DoubleVoteEvidence& evidence);
// Portable form: both wire messages plus calldata; parsed back with full checks.
Json double_vote_evidence_json(const DoubleVoteEvidence& evidence, const Int& chain_id, const Bytes& genesis_hash);
DoubleVoteEvidence double_vote_evidence_from_json(const Json& data, const Int& chain_id, const Bytes& genesis_hash);
} // namespace nano
