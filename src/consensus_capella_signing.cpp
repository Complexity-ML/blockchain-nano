#include "nano/consensus_capella_reactor.hpp"
#include "nano/consensus_capella_duty.hpp"
#include "nano/consensus_capella_deposits.hpp"
#include "nano/consensus_capella_registration.hpp"
#include "nano/consensus_proposer.hpp"
namespace nano {
namespace {
std::string owned_recipient(const std::string& input) {
  if (input.size() != 40 && input.size() != 42)
    throw std::invalid_argument("address must be 20 bytes");
  return address(input);
}
template <size_t N> std::array<uint8_t, N> signing_array(std::span<const uint8_t> bytes, size_t at) {
  std::array<uint8_t, N> out{};
  std::copy_n(bytes.begin() + at, N, out.begin());
  return out;
}
} // namespace
bool CapellaDurableReactor::prepare_local_duties_locked(uint64_t slot, const std::function<void()>& check) {
  require_available();
  const auto& c = state_->timed.clock;
  if (!rules_.slot_duration_ms || c.time_ms < c.genesis_time_ms || slot == UINT64_MAX ||
      (c.time_ms - c.genesis_time_ms) / rules_.slot_duration_ms != slot)
    return false;
  if (!local_preparation_ || (!local_preparation_->matches(*state_, rules_, slot, check) &&
                              !local_preparation_->retarget(*state_, rules_, slot, check)))
    local_preparation_.emplace(*state_, rules_, slot, check);
  if (const auto& cached = vote_preparations_[(slot / rules_.transition.consensus.epoch.ffg.slots_per_epoch) %
                                              vote_preparations_.size()];
      cached)
    local_preparation_->seed_target(*cached, *state_, check);
  if (!local_preparation_->advance(
          std::min(limits_.replay_slots, rules_.transition.consensus.epoch.ffg.slots_per_epoch), limits_.sync_trials,
          check))
    return false;
  if (const auto* target = local_preparation_->target_preparation()) {
    auto& ready = vote_preparations_[target->target().epoch % vote_preparations_.size()];
    if (!ready || !ready->ready() || !ready->matches(*state_, rules_, target->target(), check))
      ready = *target;
  }
  return true;
}
bool CapellaDurableReactor::prepare_current_duties(uint64_t slot, const std::function<void()>& check) {
  std::lock_guard lock(mutex_);
  return prepare_local_duties_locked(slot, check);
}
std::optional<Phase0SignedAttestation>
CapellaDurableReactor::sign_attestation(uint64_t index, uint64_t slot, const std::function<uint64_t()>& clock_input,
                                        const ForkCheckpointToken& expected_input, BeaconSigningJournal& journal,
                                        const BeaconSigningJournal::Signer& signer,
                                        const std::function<void()>& callback) {
  std::lock_guard lock(mutex_);
  require_available();
  if (expected_input.digest.size() != 32)
    throw StaleCapellaDuty("Stale attestation duty request");
  const auto local_clock = clock_input;
  const auto expected = expected_input;
  const auto checkpoint = callback;
  return sign_attestation_locked(index, slot, local_clock, expected, journal, signer, checkpoint);
}
std::optional<Phase0SignedAttestation> CapellaDurableReactor::sign_attestation_locked(
    uint64_t index, uint64_t slot, const std::function<uint64_t()>& local_clock, const ForkCheckpointToken& expected,
    BeaconSigningJournal& journal, const BeaconSigningJournal::Signer& signer,
    const std::function<void()>& checkpoint) {
  require_available();
  if (expected != *token_)
    throw StaleCapellaDuty("Stale attestation duty request");
  if (!local_clock || !signer)
    throw std::invalid_argument("Missing duty clock or signing provider");
  const auto& clock = state_->timed.clock;
  // Per-attempt monotonic observations: remaining in the same slot is not
  // sufficient if the independent wall clock moves backwards during signing.
  uint64_t last_time = clock.time_ms;
  bool expired = false;
  auto timely = [&] {
    const auto time = local_clock();
    expired = rules_.slot_duration_ms && time >= last_time && time >= clock.genesis_time_ms &&
              (time - clock.genesis_time_ms) / rules_.slot_duration_ms > slot;
    if (!rules_.slot_duration_ms || time < last_time || time < clock.genesis_time_ms ||
        (time - clock.genesis_time_ms) / rules_.slot_duration_ms != slot)
      return false;
    last_time = time;
    return true;
  };
  auto expiry = [&](const char* message) {
    if (expired)
      throw ExpiredCapellaDuty(message);
    throw std::runtime_error(message);
  };
  if (!timely())
    return std::nullopt;
  if (!prepare_local_duties_locked(slot, checkpoint))
    return std::nullopt;
  auto duties = local_preparation_->duties(*state_, checkpoint);
  const auto found = duties.find(index);
  if (found == duties.end())
    return std::nullopt;
  auto* duty = &found->second;
  // Non-duty keys must not reread the complete durable archive on every poll.
  // Eligible duties still verify the disk commitment before any signature.
  disk_.fork_checkpoint(chain_, genesis_, limits_.envelope_bytes, token_);
  if (journal.chain_ != chain_ || journal.execution_genesis_ != genesis_ ||
      journal.validators_genesis_ != duty->genesis_root || journal.public_key_ != duty->public_key ||
      journal.slots_per_epoch_ != rules_.transition.consensus.epoch.ffg.slots_per_epoch || &journal.disk_ == &disk_)
    throw std::invalid_argument("Signing journal does not match authenticated duty");
  if (checkpoint)
    checkpoint();
  if (!timely())
    return std::nullopt;
  duty->attestation.signature =
      journal.sign_attestation(duty->attestation.data, duty->fork_version, [&](const ConsensusRoot& root) {
        if (!timely())
          expiry("Attestation duty expired before provider");
        auto signature = signer(root);
        if (!timely())
          expiry("Attestation duty expired during provider");
        return signature;
      });
  // The journal verifies BLS after the provider returns. Verification and
  // cancellation handling can outlive the duty too; keep its reservation but
  // never return an already expired or cancelled result.
  if (checkpoint)
    checkpoint();
  if (!timely())
    expiry("Attestation duty expired after verification");
  return std::move(duty->attestation);
}
std::optional<Bytes> CapellaDurableReactor::sign_proposal(uint64_t index, uint64_t slot, std::span<const uint8_t> input,
                                                          const std::function<uint64_t()>& clock_input,
                                                          const ForkCheckpointToken& expected_input,
                                                          BeaconSigningJournal& journal,
                                                          const BeaconSigningJournal::Signer& signer,
                                                          const std::function<void()>& callback) {
  std::lock_guard lock(mutex_);
  require_available();
  if (expected_input.digest.size() != 32)
    throw StaleCapellaDuty("Stale proposal duty request");
  if (input.size() > rules_.transition.consensus.maximum_block_bytes)
    throw std::length_error("Capella proposal body bytes");
  const Bytes body(input.begin(), input.end());
  const auto local_clock = clock_input;
  const auto expected = expected_input;
  const auto checkpoint = callback;
  return sign_proposal_locked(index, slot, body, local_clock, expected, journal, signer, checkpoint);
}
std::optional<Bytes> CapellaDurableReactor::sign_proposal_locked(
    uint64_t index, uint64_t slot, std::span<const uint8_t> body, const std::function<uint64_t()>& local_clock,
    const ForkCheckpointToken& expected, BeaconSigningJournal& journal, const BeaconSigningJournal::Signer& signer,
    const std::function<void()>& checkpoint) {
  require_available();
  if (expected != *token_)
    throw StaleCapellaDuty("Stale proposal duty request");
  disk_.fork_checkpoint(chain_, genesis_, limits_.envelope_bytes, token_);
  if (!local_clock || !signer)
    throw std::invalid_argument("Missing proposal clock or signing provider");
  const auto& clock = state_->timed.clock;
  const auto& t = rules_.transition.consensus;
  validate_altair_transition_rules(t);
  if (!rules_.slot_duration_ms || clock.time_ms < clock.genesis_time_ms)
    throw std::invalid_argument("Invalid proposal clock");
  if ((clock.time_ms - clock.genesis_time_ms) / rules_.slot_duration_ms != slot ||
      state_->timed.view.current_epoch != slot / t.epoch.ffg.slots_per_epoch ||
      state_->timed.view.equivocating_indices.contains(index))
    return std::nullopt;
  uint64_t last_time = clock.time_ms;
  bool expired = false;
  auto timely = [&] {
    const auto time = local_clock();
    expired = time >= last_time && time >= clock.genesis_time_ms &&
              (time - clock.genesis_time_ms) / rules_.slot_duration_ms > slot;
    if (time < last_time || time < clock.genesis_time_ms ||
        (time - clock.genesis_time_ms) / rules_.slot_duration_ms != slot)
      return false;
    last_time = time;
    return true;
  };
  auto expiry = [&](const char* message) {
    if (expired)
      throw ExpiredCapellaDuty(message);
    throw std::runtime_error(message);
  };
  if (!timely())
    return std::nullopt;
  // Resource refusal precedes journal reservation and provider invocation.
  // Retained ancestry cannot be discarded until authenticated pruning is safe.
  if (state_->blocks.size() >= limits_.blocks)
    return std::nullopt;
  const auto head =
      phase0_fork_choice_head(
          state_->timed.view,
          {t.epoch.ffg.slots_per_epoch, t.attestation.duties.effective_balance_increment, rules_.proposer_score_boost},
          checkpoint)
          .head;
  const auto parent_pin = state_->blocks.at(head).lease(checkpoint);
  const auto& parent = *parent_pin;
  if (parent.header.slot >= slot)
    return std::nullopt;
  if (rules_.native_deposit_votes &&
      (body.size() < 168 || !capella_native_deposit_vote_known(*state_, head, body.subspan(96, 72), checkpoint)))
    return std::nullopt;
  const auto parent_context = capella_fork_block_context(
      parent.state, parent.header,
      CapellaEpochRules{t.epoch, rules_.transition.execution, rules_.transition.maximum_state_bytes}, t.state,
      checkpoint);
  validate_capella_execution_record(parent, rules_, checkpoint);
  if (parent_context.block_root != head)
    throw std::invalid_argument("Proposal parent binding mismatch");
  if (!prepare_local_duties_locked(slot, checkpoint))
    return std::nullopt;
  const auto* prepared = local_preparation_->block();
  if (!prepared)
    return std::nullopt;
  auto candidate = prepared->construct(
      slot, index, body, parent.execution_block.header, parent.execution_state,
      [&](const Int& height) { return capella_execution_history(*state_, head, height, checkpoint); },
      limits_.sync_trials, checkpoint);
  if (!candidate)
    return std::nullopt;
  const auto& message = candidate->message_ssz;
  const ConsensusBeaconHeader header{
      slot, index, head, signing_array<32>(message, 48),
      capella_beacon_body_root(std::span<const uint8_t>(message).subspan(84), t.body, t.state.sync_committee_size,
                               rules_.transition.execution, rules_.transition.withdrawals.maximum_per_payload,
                               rules_.transition.maximum_bls_changes, t.maximum_block_bytes, checkpoint)};
  // The post-state is derived locally by the complete operation transition;
  // this checks its header binding and resolves the key/domain from that state.
  const auto context = capella_fork_block_context(
      candidate->post.consensus, header,
      CapellaEpochRules{t.epoch, rules_.transition.execution, rules_.transition.maximum_state_bytes}, t.state,
      checkpoint);
  const auto member = context.registry.validators.find(index);
  if (member == context.registry.validators.end())
    throw std::invalid_argument("Missing derived proposer identity");
  const Bytes key(member->second.public_key.begin(), member->second.public_key.end());
  if (journal.chain_ != chain_ || journal.execution_genesis_ != genesis_ ||
      journal.validators_genesis_ != context.genesis_root || journal.public_key_ != key ||
      journal.slots_per_epoch_ != t.epoch.ffg.slots_per_epoch || &journal.disk_ == &disk_)
    throw std::invalid_argument("Signing journal does not match authenticated proposal");
  const auto epoch = slot / t.epoch.ffg.slots_per_epoch;
  const auto version = epoch < context.fork.epoch ? context.fork.previous_version : context.fork.current_version;
  // Allocate the result before reserving/signing, with only the signature empty.
  Bytes wire(100, 0);
  wire[0] = 100;
  wire.insert(wire.end(), message.begin(), message.end());
  if (checkpoint)
    checkpoint();
  if (!timely())
    return std::nullopt;
  const auto signature = journal.sign_proposal(header, version, [&](const ConsensusRoot& root) {
    if (!timely())
      expiry("Proposal expired before provider");
    auto result = signer(root);
    if (!timely())
      expiry("Proposal expired during provider");
    return result;
  });
  std::copy(signature.begin(), signature.end(), wire.begin() + 4);
  if (checkpoint)
    checkpoint();
  if (!timely())
    expiry("Proposal expired after verification");
  return wire;
}
std::optional<Bytes>
CapellaDurableReactor::sign_randao(uint64_t index, uint64_t slot, const std::function<uint64_t()>& clock_input,
                                   const ForkCheckpointToken& expected_input, BeaconSigningJournal& journal,
                                   const BeaconSigningJournal::Signer& signer, const std::function<void()>& callback) {
  std::lock_guard lock(mutex_);
  require_available();
  if (expected_input.digest.size() != 32)
    throw StaleCapellaDuty("Stale RANDAO duty request");
  const auto local_clock = clock_input;
  const auto expected = expected_input;
  const auto checkpoint = callback;
  return sign_randao_locked(index, slot, local_clock, expected, journal, signer, checkpoint);
}
std::optional<Bytes> CapellaDurableReactor::sign_randao_locked(uint64_t index, uint64_t slot,
                                                               const std::function<uint64_t()>& local_clock,
                                                               const ForkCheckpointToken& expected,
                                                               BeaconSigningJournal& journal,
                                                               const BeaconSigningJournal::Signer& signer,
                                                               const std::function<void()>& checkpoint) {
  require_available();
  if (expected != *token_)
    throw StaleCapellaDuty("Stale RANDAO duty request");
  if (!local_clock || !signer)
    throw std::invalid_argument("Missing RANDAO clock or signing provider");
  const auto& clock = state_->timed.clock;
  const auto& t = rules_.transition.consensus;
  validate_altair_transition_rules(t);
  if (!rules_.slot_duration_ms || clock.time_ms < clock.genesis_time_ms)
    throw std::invalid_argument("Invalid RANDAO clock");
  if ((clock.time_ms - clock.genesis_time_ms) / rules_.slot_duration_ms != slot ||
      state_->timed.view.current_epoch != slot / t.epoch.ffg.slots_per_epoch ||
      state_->timed.view.equivocating_indices.contains(index))
    return std::nullopt;
  uint64_t last_time = clock.time_ms;
  bool expired = false;
  auto timely = [&] {
    const auto time = local_clock();
    expired = time >= last_time && time >= clock.genesis_time_ms &&
              (time - clock.genesis_time_ms) / rules_.slot_duration_ms > slot;
    if (time < last_time || time < clock.genesis_time_ms ||
        (time - clock.genesis_time_ms) / rules_.slot_duration_ms != slot)
      return false;
    last_time = time;
    return true;
  };
  auto expiry = [&](const char* message) {
    if (expired)
      throw ExpiredCapellaDuty(message);
    throw std::runtime_error(message);
  };
  if (!timely())
    return std::nullopt;
  const auto head =
      phase0_fork_choice_head(
          state_->timed.view,
          {t.epoch.ffg.slots_per_epoch, t.attestation.duties.effective_balance_increment, rules_.proposer_score_boost},
          checkpoint)
          .head;
  const auto parent_pin = state_->blocks.at(head).lease(checkpoint);
  const auto& parent = *parent_pin;
  if (consensus_beacon_header_root(parent.header) != head)
    throw std::invalid_argument("RANDAO parent binding mismatch");
  if (!prepare_local_duties_locked(slot, checkpoint))
    return std::nullopt;
  const auto* prepared = local_preparation_->block();
  if (!prepared)
    return std::nullopt;
  const auto identity = prepared->proposer_for_block(slot, limits_.sync_trials, checkpoint);
  if (!identity || identity->index != index)
    return std::nullopt;
  // Non-duty keys must not reread the complete durable archive on every poll.
  // Eligible duties still verify the disk commitment before any signature.
  disk_.fork_checkpoint(chain_, genesis_, limits_.envelope_bytes, token_);
  if (journal.chain_ != chain_ || journal.execution_genesis_ != genesis_ ||
      journal.validators_genesis_ != identity->genesis_root || journal.public_key_ != identity->public_key ||
      journal.slots_per_epoch_ != t.epoch.ffg.slots_per_epoch || &journal.disk_ == &disk_)
    throw std::invalid_argument("Signing journal does not match authenticated RANDAO duty");
  ConsensusRoot epoch_root{};
  const auto epoch = slot / t.epoch.ffg.slots_per_epoch;
  for (unsigned i = 0; i < 8; ++i)
    epoch_root[i] = uint8_t(epoch >> (8 * i));
  const auto root = consensus_signing_root(
      epoch_root, consensus_domain({2, 0, 0, 0}, identity->fork_version, identity->genesis_root));
  if (checkpoint)
    checkpoint();
  if (!timely())
    return std::nullopt;
  // Serialize with retirement/import/signing on this key, without fabricating
  // a proposal reservation for an epoch-only RANDAO signature.
  std::lock_guard signing_lock(journal.mutex_);
  journal.ready();
  if (journal.retired_)
    throw std::runtime_error("Beacon signing journal permanently retired");
  if (!timely())
    return std::nullopt;
  auto signature = journal.sign(root, [&](const ConsensusRoot& signing_root) {
    auto result = signer(signing_root);
    if (!timely())
      expiry("RANDAO expired during provider");
    return result;
  });
  if (checkpoint)
    checkpoint();
  if (!timely())
    expiry("RANDAO expired after verification");
  return signature;
}

std::optional<uint64_t> CapellaDurableReactor::current_proposer(uint64_t slot, const std::function<void()>& check) {
  std::lock_guard lock(mutex_);
  require_available();
  const auto& c = state_->timed.clock;
  if ((c.time_ms - c.genesis_time_ms) / rules_.slot_duration_ms != slot)
    return std::nullopt;
  if (!prepare_local_duties_locked(slot, check))
    return std::nullopt;
  const auto* prepared = local_preparation_->block();
  if (!prepared)
    return std::nullopt;
  const auto identity = prepared->proposer_for_block(slot, limits_.sync_trials, check);
  if (!identity || state_->timed.view.equivocating_indices.contains(identity->index))
    return std::nullopt;
  return identity->index;
}
std::map<Bytes, uint64_t> CapellaDurableReactor::current_validator_indices(const std::set<Bytes>& keys,
                                                                           const std::function<void()>& check) {
  std::lock_guard lock(mutex_);
  require_available();
  std::map<Bytes, uint64_t> result;
  for (const auto& key : keys)
    if (key.size() != 48)
      throw std::invalid_argument("Validator public key width");
  if (keys.empty())
    return result;
  const auto& t = rules_.transition;
  const auto head_pin = capella_fork_head(*state_, rules_, check);
  const auto& head = *head_pin;
  if (check)
    check();
  if (validator_index_cache_ && validator_index_cache_->root == head.header.state_root &&
      validator_index_cache_->keys == keys)
    return validator_index_cache_->indices;
  ValidatorIndexCache candidate{head.header.state_root, keys,
                                capella_validator_indices(head.state.ssz, head.header.state_root, t.consensus.state,
                                                          t.execution, t.maximum_state_bytes, keys, check)};
  if (check)
    check();
  validator_index_cache_ = std::move(candidate);
  return validator_index_cache_->indices;
}
void CapellaDurableReactor::check_registered_index_locked(uint64_t index, const Bytes& public_key,
                                                          const BeaconSigningJournal& journal,
                                                          const std::function<void()>& check) {
  require_available();
  if (public_key.empty())
    return; // Fixed-index configuration retains strict identity errors.
  if (public_key.size() != 48 || public_key != journal.public_key_)
    throw std::invalid_argument("Automatic registration key differs from signing journal");
  const auto head_pin = capella_fork_head(*state_, rules_, check);
  const auto& head = *head_pin;
  const auto& t = rules_.transition;
  if (check)
    check();
  if (!validator_index_cache_ || validator_index_cache_->root != head.header.state_root ||
      !validator_index_cache_->keys.contains(public_key)) {
    const auto keys = validator_index_cache_ && validator_index_cache_->keys.contains(public_key)
                          ? validator_index_cache_->keys
                          : std::set<Bytes>{public_key};
    ValidatorIndexCache candidate{head.header.state_root, keys,
                                  capella_validator_indices(head.state.ssz, head.header.state_root, t.consensus.state,
                                                            t.execution, t.maximum_state_bytes, keys, check)};
    if (check)
      check();
    validator_index_cache_ = std::move(candidate);
  }
  const auto found = validator_index_cache_->indices.find(public_key);
  if (found == validator_index_cache_->indices.end() || found->second != index)
    throw StaleCapellaDuty("Automatic validator index changed before signing");
}
bool CapellaDurableReactor::current_duties_ready(uint64_t slot, const std::function<void()>& check) {
  std::lock_guard lock(mutex_);
  require_available();
  const auto& c = state_->timed.clock;
  if ((c.time_ms - c.genesis_time_ms) / rules_.slot_duration_ms != slot)
    return false;
  if ((c.time_ms - c.genesis_time_ms) % rules_.slot_duration_ms >= rules_.attestation_due_ms)
    return true;
  return capella_fork_head(*state_, rules_, check)->header.slot == slot;
}
std::set<uint64_t> CapellaDurableReactor::current_attesters(uint64_t slot, const std::function<void()>& check) {
  std::lock_guard lock(mutex_);
  require_available();
  if (!prepare_local_duties_locked(slot, check))
    return {};
  const auto duties = local_preparation_->duties(*state_, check);
  std::set<uint64_t> result;
  for (const auto& [index, duty] : duties)
    result.insert(index);
  return result;
}
std::optional<Phase0SignedAttestation>
CapellaDurableReactor::attest_current(uint64_t index, uint64_t slot, const std::function<uint64_t()>& clock_input,
                                      BeaconSigningJournal& journal, const BeaconSigningJournal::Signer& signer,
                                      const std::function<void()>& callback, const Bytes& registration_input) {
  std::lock_guard lock(mutex_);
  require_available();
  if (!registration_input.empty() && registration_input.size() != 48)
    throw std::invalid_argument("Invalid registration public key width");
  const auto clock = clock_input;
  const auto check = callback;
  const auto registration_public_key = registration_input;
  check_registered_index_locked(index, registration_public_key, journal, check);
  return sign_attestation_locked(index, slot, clock, *token_, journal, signer, check);
}
std::optional<Bytes>
CapellaDurableReactor::propose_current(uint64_t index, uint64_t slot, const std::string& recipient_input,
                                       size_t tx_trials, size_t vote_trials,
                                       const std::function<uint64_t()>& clock_input, BeaconSigningJournal& journal,
                                       const BeaconSigningJournal::Signer& signer,
                                       const std::function<void()>& callback, const Bytes& registration_input) {
  std::lock_guard lock(mutex_);
  require_available();
  if (!registration_input.empty() && registration_input.size() != 48)
    throw std::invalid_argument("Invalid registration public key width");
  const auto recipient = owned_recipient(recipient_input);
  const auto clock = clock_input;
  const auto check = callback;
  const auto registration_public_key = registration_input;
  return propose_current_locked(index, slot, recipient, tx_trials, vote_trials, clock, journal, signer, check,
                                registration_public_key);
}
std::optional<Bytes> CapellaDurableReactor::propose_and_admit_current(
    uint64_t index, uint64_t slot, const std::string& recipient_input, size_t tx_trials, size_t vote_trials,
    const std::function<uint64_t()>& clock_input, BeaconSigningJournal& journal,
    const BeaconSigningJournal::Signer& signer, const std::function<void()>& callback,
    const Bytes& registration_input) {
  std::lock_guard lock(mutex_);
  require_available();
  if (!registration_input.empty() && registration_input.size() != 48)
    throw std::invalid_argument("Invalid registration public key width");
  const auto recipient = owned_recipient(recipient_input);
  const auto clock = clock_input;
  const auto check = callback;
  const auto registration_public_key = registration_input;
  auto wire = propose_current_locked(index, slot, recipient, tx_trials, vote_trials, clock, journal, signer, check,
                                     registration_public_key);
  if (wire && !block_locked(*wire, check))
    throw std::runtime_error("Locally signed Capella proposal refused by admission");
  return wire;
}
std::optional<Bytes> CapellaDurableReactor::propose_current_locked(
    uint64_t index, uint64_t slot, const std::string& recipient, size_t tx_trials, size_t vote_trials,
    const std::function<uint64_t()>& clock, BeaconSigningJournal& journal, const BeaconSigningJournal::Signer& signer,
    const std::function<void()>& check, const Bytes& registration_public_key) {
  check_registered_index_locked(index, registration_public_key, journal, check);
  require_available();
  // Do not invoke even the RANDAO provider for a proposal we cannot retain.
  if (state_->blocks.size() >= limits_.blocks)
    return std::nullopt;
  const auto reveal = sign_randao_locked(index, slot, clock, *token_, journal, signer, check);
  if (!reveal)
    return std::nullopt;
  const auto body =
      prepare_local_body_from_pool_locked(index, slot, *reveal, recipient, *token_, tx_trials, vote_trials, check);
  if (!body)
    return std::nullopt;
  return sign_proposal_locked(index, slot, *body, clock, *token_, journal, signer, check);
}
} // namespace nano
