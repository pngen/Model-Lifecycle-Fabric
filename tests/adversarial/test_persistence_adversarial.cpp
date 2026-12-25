// Persistence hardening: no partial apply under any corruption.
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "mlf/client.hpp"
#include "mlf/coordinator.hpp"
#include "mlf/state_store.hpp"

#include "mlf_test.hpp"
#include "scenario.hpp"
#include "test_process_util.hpp"

using namespace mlf;
using mlftest::require_ok;

namespace {

/// Produce a valid encoding of a small but complete durable state.
std::vector<std::uint8_t> valid_state(std::uint64_t seed) {
  mlftest::Scenario scenario = mlftest::make_scenario(seed);
  require_ok(mlftest::promote_immediately(*scenario.engine, scenario, scenario.v1, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "promote");
  const auto state = scenario.engine->export_durable_state();
  std::vector<std::uint8_t> bytes;
  const StateStoreResult result = serialize_durable_state(
      *state, DecodeLimits::from_bounds(scenario.engine->bounds()), bytes);
  require_ok(Decision(result.ok() ? OutcomeCode::Ok : OutcomeCode::Rejected), "serialize");
  return bytes;
}

StateStoreStatus decode_status(const std::vector<std::uint8_t>& bytes) {
  DurableState state;
  return deserialize_durable_state(bytes.data(), bytes.size(), DecodeLimits{}, state).status;
}

}  // namespace

MLF_TEST(persistence_adversarial, an_empty_file_is_truncated) {
  DurableState state;
  const StateStoreResult result = deserialize_durable_state(nullptr, 0, DecodeLimits{}, state);
  MLF_CHECK(result.status == StateStoreStatus::Truncated);
}

MLF_TEST(persistence_adversarial, a_truncated_header_is_detected_at_every_prefix) {
  const std::vector<std::uint8_t> bytes = valid_state(201);
  for (std::size_t prefix = 0; prefix < bytes.size(); ++prefix) {
    DurableState state;
    const StateStoreResult result =
        deserialize_durable_state(bytes.data(), prefix, DecodeLimits{}, state);
    MLF_CHECK_MSG(!result.ok(), "prefix " + std::to_string(prefix) + " unexpectedly loaded");
  }
}

MLF_TEST(persistence_adversarial, a_wrong_magic_is_rejected) {
  std::vector<std::uint8_t> bytes = valid_state(202);
  bytes[0] = 'X';
  MLF_CHECK(decode_status(bytes) == StateStoreStatus::BadMagic);
}

MLF_TEST(persistence_adversarial, an_unsupported_version_is_rejected) {
  std::vector<std::uint8_t> bytes = valid_state(203);
  bytes[4] = 99;
  MLF_CHECK(decode_status(bytes) == StateStoreStatus::UnsupportedVersion);
}

MLF_TEST(persistence_adversarial, a_corrupt_integrity_check_is_rejected) {
  std::vector<std::uint8_t> bytes = valid_state(204);
  // Flip one payload byte without touching the CRC.
  bytes[bytes.size() / 2] ^= 0x40;
  MLF_CHECK(decode_status(bytes) == StateStoreStatus::IntegrityFailure);
}

MLF_TEST(persistence_adversarial, a_modified_crc_does_not_help) {
  std::vector<std::uint8_t> bytes = valid_state(205);
  bytes[kFrameHeaderSize] ^= 0x01;
  bytes.back() ^= 0xFF;
  const StateStoreStatus status = decode_status(bytes);
  MLF_CHECK(status == StateStoreStatus::IntegrityFailure);
}

MLF_TEST(persistence_adversarial, every_single_byte_flip_is_rejected) {
  const std::vector<std::uint8_t> bytes = valid_state(206);
  std::size_t accepted = 0;
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    std::vector<std::uint8_t> mutated = bytes;
    mutated[i] ^= 0x80;
    DurableState state;
    const StateStoreResult result =
        deserialize_durable_state(mutated.data(), mutated.size(), DecodeLimits{}, state);
    if (result.ok()) ++accepted;
  }
  MLF_CHECK_MSG(accepted == 0, "byte flips accepted: " + std::to_string(accepted));
}

MLF_TEST(persistence_adversarial, a_declared_payload_beyond_the_bound_is_rejected) {
  std::vector<std::uint8_t> bytes = valid_state(207);
  bytes[12] = 0xFF;
  bytes[13] = 0xFF;
  bytes[14] = 0xFF;
  bytes[15] = 0x7F;
  const StateStoreStatus status = decode_status(bytes);
  MLF_CHECK(status == StateStoreStatus::BoundsExceeded || status == StateStoreStatus::Truncated ||
            status == StateStoreStatus::IntegrityFailure);
}

MLF_TEST(persistence_adversarial, decode_limits_reject_an_oversized_registry) {
  mlftest::Scenario scenario = mlftest::make_scenario(208);
  const auto state = scenario.engine->export_durable_state();
  std::vector<std::uint8_t> bytes;
  require_ok(Decision(serialize_durable_state(*state, DecodeLimits::from_bounds(scenario.engine->bounds()),
                                              bytes)
                          .ok()
                          ? OutcomeCode::Ok
                          : OutcomeCode::Rejected),
             "serialize");

  DecodeLimits restrictive;
  restrictive.max_models = 0;
  DurableState decoded;
  const StateStoreResult result =
      deserialize_durable_state(bytes.data(), bytes.size(), restrictive, decoded);
  MLF_CHECK(!result.ok());
  MLF_CHECK(result.status == StateStoreStatus::BoundsExceeded ||
            result.status == StateStoreStatus::InvalidContent);
}

MLF_TEST(persistence_adversarial, a_rejected_load_leaves_the_engine_untouched) {
  mlftest::Scenario scenario = mlftest::make_scenario(209);
  require_ok(mlftest::promote_immediately(*scenario.engine, scenario, scenario.v1, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "promote");
  const std::size_t models_before = scenario.engine->models().size();
  const std::size_t versions_before = scenario.engine->all_versions().size();
  const std::string authority_before =
      std::string(to_string(scenario.engine->query_authority(scenario.global).outcome));

  DurableState hostile;
  hostile.format_version = kStateFormatVersion;
  hostile.epoch = next_generation(scenario.engine->epoch());
  // A version that references a model which does not exist.
  ModelVersionRecord orphan;
  orphan.model = ModelId(999);
  orphan.version = ModelVersionId(999);
  orphan.generation = ModelGeneration(1);
  orphan.lifecycle_generation = LifecycleGeneration(1);
  orphan.artifact.set_id = ArtifactSetId(1);
  orphan.artifact.generation = ArtifactGeneration(1);
  orphan.artifact.digest = "d";
  hostile.versions[std::make_pair(999ull, 999ull)] = orphan;

  const Decision decision = scenario.engine->import_durable_state(hostile, hostile.epoch);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK_EQ(scenario.engine->models().size(), models_before);
  MLF_CHECK_EQ(scenario.engine->all_versions().size(), versions_before);
  MLF_CHECK_EQ(std::string(to_string(scenario.engine->query_authority(scenario.global).outcome)),
               authority_before);
}

MLF_TEST(persistence_adversarial, a_retired_generation_cannot_be_persisted_as_authoritative) {
  mlftest::Scenario scenario = mlftest::make_scenario(210);
  require_ok(mlftest::promote_immediately(*scenario.engine, scenario, scenario.v2, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "v2");
  RetirementRequest retirement;
  retirement.model = scenario.model;
  retirement.version = scenario.v1;
  retirement.epoch = scenario.engine->epoch();
  require_ok(scenario.engine->retire(retirement), "retire");

  const auto state = scenario.engine->export_durable_state();
  DurableState hostile = *state;
  const ModelVersionRecord retired = mlftest::version_of(*scenario.engine, scenario.v1);
  MLF_CHECK(retired.retired());
  AuthorityBinding binding;
  binding.scope = scenario.global;
  binding.scope_generation = mlftest::generation_of(*scenario.engine, scenario.global);
  binding.model = scenario.model;
  binding.version = scenario.v1;
  binding.model_generation = retired.generation;
  binding.kind = AuthorityKind::Exclusive;
  binding.granted_sequence = Sequence(1);
  hostile.authority[scenario.global.raw()] = {binding};

  LifecycleEngine fresh;
  const Decision decision = fresh.import_durable_state(hostile, next_generation(hostile.epoch));
  MLF_CHECK(!decision.allowed());
}

MLF_TEST(persistence_adversarial, an_impossible_lifecycle_state_is_rejected) {
  mlftest::Scenario scenario = mlftest::make_scenario(212);
  DurableState hostile = *scenario.engine->export_durable_state();
  for (auto& entry : hostile.versions) {
    entry.second.state = static_cast<LifecycleState>(200);
  }
  LifecycleEngine fresh;
  const Decision decision = fresh.import_durable_state(hostile, next_generation(hostile.epoch));
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::InvalidLifecycleTransition));
  // Nothing was applied.
  MLF_CHECK(fresh.all_versions().empty());
}

MLF_TEST(persistence_adversarial, a_scope_identity_hole_is_rejected) {
  mlftest::Scenario scenario = mlftest::make_scenario(213);
  DurableState hostile = *scenario.engine->export_durable_state();
  // Removing an interior scope leaves the remaining identities non-contiguous,
  // which would let a later registration collide with an existing identity.
  hostile.scopes.erase(hostile.scopes.begin() + 1);
  LifecycleEngine fresh;
  const Decision decision = fresh.import_durable_state(hostile, next_generation(hostile.epoch));
  MLF_CHECK(!decision.allowed());
}

MLF_TEST(persistence_adversarial, duplicate_scope_paths_are_rejected) {
  mlftest::Scenario scenario = mlftest::make_scenario(214);
  DurableState hostile = *scenario.engine->export_durable_state();
  hostile.scopes.back().path = hostile.scopes.front().path;
  LifecycleEngine fresh;
  MLF_CHECK(!fresh.import_durable_state(hostile, next_generation(hostile.epoch)).allowed());
}

MLF_TEST(persistence_adversarial, an_authority_binding_without_a_granting_sequence_is_rejected) {
  mlftest::Scenario scenario = mlftest::make_scenario(216);
  require_ok(mlftest::promote_immediately(*scenario.engine, scenario, scenario.v1, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "promote");
  DurableState hostile = *scenario.engine->export_durable_state();
  for (auto& entry : hostile.authority) {
    for (AuthorityBinding& binding : entry.second) binding.granted_sequence = Sequence{};
  }
  LifecycleEngine fresh;
  const Decision decision = fresh.import_durable_state(hostile, next_generation(hostile.epoch));
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::SequenceRegression));
}

MLF_TEST(persistence_adversarial, an_authority_binding_for_an_unknown_rollout_is_rejected) {
  mlftest::Scenario scenario = mlftest::make_scenario(215);
  require_ok(mlftest::promote_immediately(*scenario.engine, scenario, scenario.v1, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "promote");
  DurableState hostile = *scenario.engine->export_durable_state();
  for (auto& entry : hostile.authority) {
    for (AuthorityBinding& binding : entry.second) {
      binding.rollout = RolloutId(9999);
      binding.rollout_generation = RolloutGeneration(1);
    }
  }
  LifecycleEngine fresh;
  MLF_CHECK(!fresh.import_durable_state(hostile, next_generation(hostile.epoch)).allowed());
}

MLF_TEST(persistence_adversarial, a_partial_temporary_file_is_never_loaded) {
  const std::string path = mlftest::scratch_path("partial", ".mlfs");
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << "MLFS";
    stream.flush();
  }
  DurableState state;
  const StateStoreResult result = load_durable_state(path, DecodeLimits{}, state);
  MLF_CHECK(!result.ok());
  MLF_CHECK(result.status == StateStoreStatus::Truncated);
  mlftest::remove_file(path);
}

// ---------------------------------------------------------------------------
// What was written can be read, and what was acknowledged is there
// ---------------------------------------------------------------------------
namespace {

/// Write the state of an engine and read it into a fresh one with equal bounds.
Decision reload(const LifecycleEngine& engine, const EngineConfig& config,
                LifecycleEngine& target) {
  const DecodeLimits limits = DecodeLimits::from_bounds(config.bounds);
  const auto state = engine.export_durable_state();
  std::vector<std::uint8_t> bytes;
  StateStoreResult result = serialize_durable_state(*state, limits, bytes);
  DurableState decoded;
  if (result.ok()) result = deserialize_durable_state(bytes.data(), bytes.size(), limits, decoded);
  if (!result.ok()) {
    return Decision(OutcomeCode::Rejected, Reason(ReasonCode::SnapshotGenerationStale,
                                                  std::string(to_string(result.status)) + ": " +
                                                      result.detail));
  }
  return target.import_durable_state(decoded, next_generation(decoded.epoch));
}

RegisterModelMessage model_named(const std::string& name) {
  RegisterModelMessage message;
  message.name = name;
  message.provenance = Provenance::Synthetic;
  return message;
}

DurableState stored_state(const std::string& path) {
  DurableState state;
  const StateStoreResult result = load_durable_state(path, DecodeLimits{}, state);
  if (!result.ok()) throw mlftest::Failure("state could not be loaded: " + result.detail);
  return state;
}

}  // namespace

MLF_TEST(persistence_adversarial, a_short_name_bound_keeps_details_readable) {
  EngineConfig config;
  config.bounds.max_name_length = 24;
  mlftest::Scenario scenario = mlftest::make_scenario(1201, 1024, config);
  require_ok(scenario.engine->publish_compatibility(scenario.v1, scenario.environment,
                                                    CompatibilityOutcome::COMPATIBLE,
                                                    std::string(120, 'd'), Provenance::Synthetic),
             "detail within its own bound");
  LifecycleEngine recovered(config);
  const Decision decision = reload(*scenario.engine, config, recovered);
  MLF_CHECK_MSG(decision.allowed(), decision.render());
}

MLF_TEST(persistence_adversarial, many_committed_promotions_stay_readable) {
  EngineConfig config;
  config.bounds.max_models = 1;
  mlftest::Scenario scenario = mlftest::make_scenario(1202, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  for (int i = 0; i < 70; ++i) {
    require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.global,
                                            ModelVersionId{})
                   .decision,
               "promote");
    RevalidationRequest revalidate;
    revalidate.model = scenario.model;
    revalidate.version = scenario.v1;
    static_cast<void>(engine.revalidate(revalidate));
    require_ok(engine.publish_compatibility(scenario.v1, scenario.environment,
                                            CompatibilityOutcome::COMPATIBLE, "again",
                                            Provenance::Synthetic),
               "compatibility");
  }
  LifecycleEngine recovered(config);
  const Decision decision = reload(engine, config, recovered);
  MLF_CHECK_MSG(decision.allowed(), decision.render());
}

MLF_TEST(persistence_adversarial, a_policy_with_repeated_kinds_stays_readable) {
  mlftest::Scenario scenario = mlftest::make_scenario(1203);
  LifecyclePolicy policy = scenario.engine->current_policy();
  policy.generation = next_generation(policy.generation);
  policy.globally_required_evidence.assign(30, EvidenceKind::Signature);
  policy.promotable_scope_kinds.assign(20, ScopeKind::Cluster);
  require_ok(scenario.engine->set_policy(policy), "policy");
  LifecycleEngine recovered;
  const Decision decision = reload(*scenario.engine, EngineConfig{}, recovered);
  MLF_CHECK_MSG(decision.allowed(), decision.render());
  MLF_CHECK_EQ(recovered.current_policy().globally_required_evidence.size(), 1u);
}

MLF_TEST(persistence_adversarial, a_requirement_that_could_not_be_read_back_is_refused) {
  mlftest::Scenario scenario = mlftest::make_scenario(1204);
  RegisterVersionRequest request;
  request.model = scenario.model;
  request.label = "long";
  request.artifact.set_id = ArtifactSetId(4);
  request.artifact.generation = ArtifactGeneration(1);
  request.artifact.digest = "long";
  request.requirements.runtime = std::string(300, 'r');
  ModelVersionId version;
  const Decision refused = scenario.engine->register_version(request, version);
  MLF_CHECK(!refused.allowed());
  MLF_CHECK(refused.has(ReasonCode::BoundsStringLength));
}

MLF_TEST(persistence_adversarial, an_allocator_never_hands_out_a_used_identity) {
  mlftest::Scenario scenario = mlftest::make_scenario(1205);
  DurableState state = *scenario.engine->export_durable_state();
  state.next_version_id = 1;
  LifecycleEngine recovered;
  require_ok(recovered.import_durable_state(state, next_generation(state.epoch)), "import");
  RegisterVersionRequest request;
  request.model = scenario.model;
  request.label = "3.0.0";
  request.artifact.set_id = ArtifactSetId(4);
  request.artifact.generation = ArtifactGeneration(1);
  request.artifact.digest = "third";
  ModelVersionId version;
  require_ok(recovered.register_version(request, version), "register");
  MLF_CHECK_EQ(recovered.versions(scenario.model).size(), 3u);
  MLF_CHECK_EQ(mlftest::version_of(recovered, version).label, std::string("3.0.0"));
}

MLF_TEST(persistence_adversarial, a_file_with_more_or_less_than_its_sections_is_refused) {
  const std::vector<std::uint8_t> valid = valid_state(1206);
  std::vector<std::uint8_t> longer = valid;
  longer.push_back(0);
  MLF_CHECK(decode_status(longer) != StateStoreStatus::Ok);

  // Cut the last section, the allocators, and make length and checksum fit again.
  constexpr std::size_t kAllocators = 2 + 4 + 13 * 8;
  std::vector<std::uint8_t> shorter(valid.begin(),
                                    valid.end() - static_cast<std::ptrdiff_t>(kAllocators + 4));
  const auto put32 = [](std::vector<std::uint8_t>& out, std::size_t at, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i) {
      out[at + i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xffu);
    }
  };
  put32(shorter, 8, static_cast<std::uint32_t>(shorter.size() - 12));
  const std::uint32_t checksum = crc32(shorter.data(), shorter.size());
  shorter.resize(shorter.size() + 4);
  put32(shorter, shorter.size() - 4, checksum);
  MLF_CHECK_EQ(decode_status(shorter), StateStoreStatus::InvalidContent);
}

MLF_TEST(persistence_adversarial, every_saved_view_is_a_snapshot_of_its_own) {
  mlftest::Scenario scenario = mlftest::make_scenario(1207);
  const auto first = scenario.engine->export_durable_state();
  const auto second = scenario.engine->export_durable_state();
  MLF_CHECK(second->generation > first->generation);
}

MLF_TEST(persistence_adversarial, a_restart_never_uses_an_epoch_twice) {
  const std::string path = mlftest::scratch_path("epoch-reuse", ".mlfs");
  mlftest::remove_file(path);
  CoordinatorConfig config;
  config.state_path = path;
  std::vector<std::uint64_t> epochs;
  for (int start = 0; start < 3; ++start) {
    // Nothing happens between the restarts: only the epoch itself is there to save.
    LifecycleCoordinator coordinator(config);
    std::string error;
    MLF_CHECK_MSG(coordinator.start(error), error);
    epochs.push_back(coordinator.engine().epoch().raw());
    coordinator.stop();
  }
  mlftest::remove_file(path);
  MLF_CHECK(epochs[1] > epochs[0]);
  MLF_CHECK(epochs[2] > epochs[1]);
}

MLF_TEST(persistence_adversarial, a_state_that_cannot_be_opened_is_not_a_first_start) {
  // A directory cannot be read as a file, and it is certainly there.
  CoordinatorConfig config;
  config.state_path = mlftest::scratch_dir();
  LifecycleCoordinator coordinator(config);
  std::string error;
  const bool started = coordinator.start(error);
  coordinator.stop();
  MLF_CHECK(!started);
  MLF_CHECK(error.find("durable state") != std::string::npos);
}

MLF_TEST(persistence_adversarial, a_change_that_cannot_be_saved_is_taken_back) {
  const std::string path = mlftest::scratch_path("taken-back", ".mlfs");
  const std::filesystem::path blocker = path + ".tmp";
  mlftest::remove_file(path);
  mlftest::InProcessCoordinator coordinator;
  CoordinatorConfig config;
  config.state_path = path;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error, config), error);
  LifecycleClient client;
  MLF_CHECK(client.connect("127.0.0.1", coordinator.port(), error));
  MLF_CHECK(client.call(model_named("kept"), error).ok());
  // The temporary file cannot be created while a directory has its name.
  std::filesystem::create_directory(blocker);
  const Reply lost = client.call(model_named("lost"), error);
  std::filesystem::remove(blocker);
  MLF_CHECK(!lost.ok());
  MLF_CHECK_EQ(lost.reasons.front().code, ReasonCode::TransactionRolledBack);
  const Reply state = client.call(QueryStateMessage{}, error);
  MLF_CHECK_MSG(state.ok(), state.render());
  MLF_CHECK_EQ(state.u64("models"), 1u);
  // The next change is saved, and the one that failed is not saved along with it.
  MLF_CHECK(client.call(model_named("next"), error).ok());
  client.close();
  coordinator.stop();
  const DurableState saved = stored_state(path);
  mlftest::remove_file(path);
  MLF_CHECK_EQ(saved.models.size(), 2u);
  for (const auto& entry : saved.models) MLF_CHECK(entry.second.name != "lost");
}

MLF_TEST(persistence_adversarial, scopes_and_approvals_are_durable_once_acknowledged) {
  const std::string path = mlftest::scratch_path("acknowledged", ".mlfs");
  mlftest::remove_file(path);
  mlftest::InProcessCoordinator coordinator;
  CoordinatorConfig config;
  config.state_path = path;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error, config), error);
  LifecycleClient client;
  MLF_CHECK(client.connect("127.0.0.1", coordinator.port(), error));
  MLF_CHECK(client.call(model_named("m"), error).ok());
  RegisterVersionMessage version;
  version.model = ModelId(1);
  version.label = "1";
  version.artifact.set_id = ArtifactSetId(1);
  version.artifact.generation = ArtifactGeneration(1);
  version.artifact.digest = "d";
  MLF_CHECK(client.call(version, error).ok());
  RegisterScopeMessage scope;
  scope.path = "global/cluster:late";
  MLF_CHECK(client.call(scope, error).ok());
  const std::size_t scopes = stored_state(path).scopes.size();
  PublishEvidenceMessage approval;
  approval.version = ModelVersionId(1);
  approval.kind = EvidenceKind::ManualApproval;
  approval.verdict = EvidenceVerdict::Satisfied;
  approval.provenance = Provenance::Real;
  MLF_CHECK(client.call(approval, error).ok());
  const std::size_t evidence = stored_state(path).evidence.size();
  client.close();
  coordinator.stop();
  mlftest::remove_file(path);
  MLF_CHECK_EQ(scopes, 2u);
  MLF_CHECK_EQ(evidence, 1u);
}
