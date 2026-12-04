#include "nano/slashing_evidence.hpp"
namespace nano {
namespace {
Bytes word_int(const Int& value) {
  return bytes(value, 32);
}
Bytes word(uint64_t value) {
  return bytes(Int(std::to_string(value)), 32);
}
Bytes padded(Bytes data) {
  data.resize((data.size() + 31) / 32 * 32, 0);
  return data;
}
FinalityVote decode_wire(const Json& wire, const Int& chain_id, const Bytes& genesis_hash) {
  if (!wire.is_string() || wire.get_ref<const std::string&>().size() > 2048)
    throw std::invalid_argument("invalid evidence vote message");
  auto message = Json::parse(wire.get<std::string>());
  if (!message.is_object() || message.size() != 11 || message.at("type") != "nano/bft/vote" ||
      message.at("version") != 1)
    throw std::invalid_argument("invalid evidence vote envelope");
  if (quantity(message.at("chainId")) != chain_id || unhex(message.at("genesisHash")) != genesis_hash)
    throw std::invalid_argument("evidence vote domain mismatch");
  FinalityVote vote;
  vote.height = u64(quantity(message.at("height")));
  vote.round = u64(quantity(message.at("round")));
  auto step = message.at("step").get<std::string>();
  if (step != "prevote" && step != "precommit")
    throw std::invalid_argument("invalid evidence vote step");
  vote.step = step == "prevote" ? VoteStep::prevote : VoteStep::precommit;
  vote.validator_set_hash = unhex(message.at("validatorSetHash"));
  if (!message.at("blockHash").is_null())
    vote.block_hash = unhex(message.at("blockHash"));
  vote.validator = address(message.at("validator").get<std::string>());
  vote.signature = unhex(message.at("signature"));
  if (encode_vote_message(vote, chain_id, genesis_hash) != wire.get<std::string>())
    throw std::invalid_argument("non-canonical evidence vote message");
  return vote;
}
} // namespace
void check_double_vote(const DoubleVoteEvidence& e, const Int& chain_id, const Bytes& genesis_hash) {
  const auto& a = e.first;
  const auto& b = e.second;
  if (!verify_vote(a, chain_id, genesis_hash) || !verify_vote(b, chain_id, genesis_hash))
    throw std::invalid_argument("evidence vote signature invalid");
  if (address(a.validator) != address(b.validator) || a.height != b.height || a.round != b.round || a.step != b.step ||
      a.validator_set_hash != b.validator_set_hash)
    throw std::invalid_argument("evidence votes do not share one slot");
  if (a.block_hash == b.block_hash)
    throw std::invalid_argument("evidence votes do not conflict");
}
Bytes encode_vote_tuple(const FinalityVote& vote) {
  if (vote.validator_set_hash.size() != 32 || (vote.block_hash && vote.block_hash->size() != 32) ||
      vote.signature.size() != 65)
    throw std::invalid_argument("vote cannot be ABI encoded");
  Bytes out;
  for (const Bytes& part :
       std::vector<Bytes>{word(vote.height), word(vote.round), word(uint64_t(static_cast<unsigned>(vote.step))),
                          vote.validator_set_hash, vote.block_hash ? *vote.block_hash : Bytes(32, 0),
                          word(uint64_t(vote.block_hash ? 0 : 1)), word_int(integer(unhex(address(vote.validator)))),
                          word(uint64_t(8 * 32))})
    out = concat(out, part);
  out = concat(out, word(uint64_t(vote.signature.size())));
  return concat(out, padded(vote.signature));
}
Bytes encode_double_vote_report(const DoubleVoteEvidence& evidence) {
  auto first = encode_vote_tuple(evidence.first), second = encode_vote_tuple(evidence.second);
  Bytes out = unhex("a1b62cbf");
  out = concat(out, word(uint64_t(64)));
  out = concat(out, word(uint64_t(64 + first.size())));
  return concat(concat(out, first), second);
}
Json double_vote_evidence_json(const DoubleVoteEvidence& e, const Int& chain_id, const Bytes& genesis_hash) {
  check_double_vote(e, chain_id, genesis_hash);
  return {{"version", 1},
          {"validator", address(e.first.validator)},
          {"height", quantity(Int(std::to_string(e.first.height)))},
          {"round", quantity(Int(std::to_string(e.first.round)))},
          {"step", e.first.step == VoteStep::prevote ? "prevote" : "precommit"},
          {"votes", Json::array({encode_vote_message(e.first, chain_id, genesis_hash),
                                 encode_vote_message(e.second, chain_id, genesis_hash)})},
          {"calldata", hex(encode_double_vote_report(e))}};
}
DoubleVoteEvidence double_vote_evidence_from_json(const Json& data, const Int& chain_id, const Bytes& genesis_hash) {
  if (!data.is_object() || data.value("version", 0) != 1 || !data.contains("votes") || !data.at("votes").is_array() ||
      data.at("votes").size() != 2)
    throw std::invalid_argument("invalid double-vote evidence");
  DoubleVoteEvidence e{decode_wire(data.at("votes")[0], chain_id, genesis_hash),
                       decode_wire(data.at("votes")[1], chain_id, genesis_hash)};
  check_double_vote(e, chain_id, genesis_hash);
  return e;
}
} // namespace nano
