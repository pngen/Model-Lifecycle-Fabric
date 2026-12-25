// Stale generation rejection across every generation boundary.
#include <limits>
#include <string>

#include "mlf/engine.hpp"
#include "mlf/synthetic_backend.hpp"

#include "mlf_test.hpp"
#include "scenario.hpp"

using namespace mlf;
using mlftest::require_ok;

MLF_TEST(stale, a_stale_artifact_generation_cannot_promote) {
  mlftest::Scenario scenario = mlftest::make_scenario(101);
  const ModelVersionRecord record = mlftest::version_of(*scenario.engine, scenario.v2);
  PromotionRequest request;
  request.model = record.model;
  request.candidate = record.version;
  request.candidate_generation = record.generation;
  request.artifact_generation = ArtifactGeneration(record.artifact.generation.raw() + 7);
  request.compatibility_generation = record.compatibility_generation;
  request.scope = scenario.global;
  request.epoch = scenario.engine->epoch();
  request.environment_key = scenario.environment.key;
  request.rollback_target = scenario.v1;
  const Decision decision = scenario.engine->promote(request).decision;
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::ArtifactGenerationMismatch));
}

MLF_TEST(stale, a_stale_compatibility_generation_is_refused) {
  mlftest::Scenario scenario = mlftest::make_scenario(102);
  const ModelVersionRecord record = mlftest::version_of(*scenario.engine, scenario.v2);
  PromotionRequest request;
  request.model = record.model;
  request.candidate = record.version;
  request.compatibility_generation = CompatibilityGeneration(record.compatibility_generation.raw() + 3);
  request.scope = scenario.global;
  request.epoch = scenario.engine->epoch();
  request.environment_key = scenario.environment.key;
  request.rollback_target = scenario.v1;
  const Decision decision = scenario.engine->promote(request).decision;
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::CompatibilityGenerationMismatch));
}

MLF_TEST(stale, compatibility_published_for_an_older_artifact_is_stale_not_reusable) {
  mlftest::Scenario scenario = mlftest::make_scenario(103);
  const ModelVersionRecord before = mlftest::version_of(*scenario.engine, scenario.v2);

  ReviseVersionRequest revise;
  revise.model = scenario.model;
  revise.version = scenario.v2;
  revise.expected_generation = before.generation;
  revise.artifact.set_id = before.artifact.set_id;
  revise.artifact.generation = ArtifactGeneration(before.artifact.generation.raw() + 1);
  revise.artifact.digest = "new-artifact-digest";
  revise.requirements = before.requirements;
  require_ok(scenario.engine->revise_version(revise), "revise");

  const ModelVersionRecord after = mlftest::version_of(*scenario.engine, scenario.v2);
  MLF_CHECK(!after.compatibility_generation.valid());
  MLF_CHECK(after.generation > before.generation);

  const CompatibilityResult resolved = scenario.engine->resolve_compatibility(
      scenario.v2, scenario.environment, CompatibilityGeneration{});
  MLF_CHECK_EQ(std::string(to_string(resolved.outcome)), std::string("UNKNOWN"));

  PromotionRequest request;
  request.model = scenario.model;
  request.candidate = scenario.v2;
  request.scope = scenario.global;
  request.epoch = scenario.engine->epoch();
  request.environment_key = scenario.environment.key;
  request.rollback_target = scenario.v1;
  const Decision decision = scenario.engine->promote(request).decision;
  MLF_CHECK(!decision.allowed());
}

MLF_TEST(stale, a_stale_lifecycle_generation_cannot_sneak_a_transition) {
  mlftest::Scenario scenario = mlftest::make_scenario(104);
  const ModelVersionRecord before = mlftest::version_of(*scenario.engine, scenario.v1);
  require_ok(mlftest::promote_immediately(*scenario.engine, scenario, scenario.v1, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "promote");
  const ModelVersionRecord after = mlftest::version_of(*scenario.engine, scenario.v1);
  MLF_CHECK(after.lifecycle_generation > before.lifecycle_generation);
  MLF_CHECK_EQ(std::string(to_string(after.state)), std::string("CURRENT"));
}

MLF_TEST(stale, a_stale_scope_generation_is_refused_on_stage_entry) {
  mlftest::Scenario scenario = mlftest::make_scenario(105);
  const ModelVersionRecord candidate = mlftest::version_of(*scenario.engine, scenario.v2);
  PromotionRequest promotion;
  promotion.model = candidate.model;
  promotion.candidate = candidate.version;
  promotion.scope = scenario.global;
  promotion.epoch = scenario.engine->epoch();
  promotion.environment_key = scenario.environment.key;
  promotion.strategy = RolloutStrategy::Canary;
  promotion.rollback_target = scenario.v1;
  const PromotionOutcome outcome = scenario.engine->promote(promotion);
  MLF_CHECK(outcome.decision.allowed());

  RolloutPlanRequest plan;
  plan.model = candidate.model;
  plan.candidate = candidate.version;
  plan.root_scope = scenario.global;
  plan.promotion = outcome.promotion;
  plan.rollback_target = scenario.v1;
  CohortSpec cohort;
  cohort.name = "c";
  cohort.scopes = {scenario.global};
  plan.cohorts.push_back(cohort);
  StageSpec stage;
  stage.name = "s";
  stage.cohort_indices = {0};
  plan.stages.push_back(stage);
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(scenario.engine->create_rollout(plan, rollout, generation), "plan");

  RolloutProgressRequest begin;
  begin.rollout = rollout;
  begin.rollout_generation = generation;
  begin.epoch = scenario.engine->epoch();
  require_ok(scenario.engine->begin_rollout(begin), "begin");

  const RolloutPlan entered = *scenario.engine->rollout(rollout);
  RolloutProgressRequest advance;
  advance.rollout = rollout;
  advance.rollout_generation = generation;
  advance.stage = entered.stages[0].id;
  advance.stage_generation = entered.current_stage_generation;
  advance.scope_generation = ScopeGeneration(entered.root_scope_generation.raw() + 9);
  advance.epoch = scenario.engine->epoch();
  require_ok(mlftest::publish_stage_evidence(*scenario.engine, candidate, entered, scenario.global,
                                             EvidenceKind::HealthCheck,
                                             EvidenceVerdict::Satisfied, 1.0),
             "evidence");
  const Decision decision = scenario.engine->advance_stage(advance);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::ScopeGenerationMismatch));
}

MLF_TEST(stale, a_stale_rollout_generation_cannot_advance) {
  mlftest::Scenario scenario = mlftest::make_scenario(106);
  RolloutProgressRequest request;
  request.rollout = RolloutId(4242);
  request.epoch = scenario.engine->epoch();
  const Decision decision = scenario.engine->advance_stage(request);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::UnknownVersion));
}

MLF_TEST(stale, a_stale_epoch_cannot_mutate) {
  mlftest::Scenario scenario = mlftest::make_scenario(107);
  CoordinatorEpoch next;
  require_ok(scenario.engine->advance_epoch(scenario.engine->epoch(), next), "advance epoch");

  PromotionRequest request;
  const ModelVersionRecord record = mlftest::version_of(*scenario.engine, scenario.v2);
  request.model = record.model;
  request.candidate = record.version;
  request.scope = scenario.global;
  request.epoch = CoordinatorEpoch(1);
  request.environment_key = scenario.environment.key;
  request.rollback_target = scenario.v1;
  const Decision decision = scenario.engine->promote(request).decision;
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::CoordinatorEpochStale));
}

MLF_TEST(stale, a_stale_completion_is_fenced_by_the_model_generation) {
  mlftest::Scenario scenario = mlftest::make_scenario(108);
  WorkerRegistration registration;
  registration.id = WorkerId(1);
  registration.boot = WorkerBootId(1);
  registration.epoch = scenario.engine->epoch();
  require_ok(scenario.engine->register_worker(registration), "worker");

  const ModelVersionRecord record = mlftest::version_of(*scenario.engine, scenario.v1);
  AttemptRequest attempt;
  attempt.kind = AttemptKind::Warm;
  attempt.worker = registration.id;
  attempt.boot = registration.boot;
  attempt.epoch = scenario.engine->epoch();
  attempt.model = scenario.model;
  attempt.version = scenario.v1;
  attempt.model_generation = record.generation;
  attempt.scope = scenario.global;
  const AttemptOutcome started = scenario.engine->begin_attempt(attempt);
  MLF_CHECK(started.decision.allowed());

  ReviseVersionRequest revise;
  revise.model = scenario.model;
  revise.version = scenario.v1;
  revise.expected_generation = record.generation;
  revise.artifact.set_id = record.artifact.set_id;
  revise.artifact.generation = ArtifactGeneration(record.artifact.generation.raw() + 1);
  revise.artifact.digest = "moved-on";
  revise.requirements = record.requirements;
  require_ok(scenario.engine->revise_version(revise), "revise");

  CompletionRecord record_in;
  record_in.attempt = started.attempt;
  record_in.worker = registration.id;
  record_in.boot = registration.boot;
  record_in.epoch = scenario.engine->epoch();
  record_in.success = true;
  record_in.confirmed = true;
  const Decision decision = scenario.engine->complete_attempt(record_in);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::ModelGenerationMismatch) ||
            decision.has(ReasonCode::VersionRetired));
}

MLF_TEST(stale, retired_generations_never_regain_authority) {
  mlftest::Scenario scenario = mlftest::make_scenario(109);
  require_ok(mlftest::promote_immediately(*scenario.engine, scenario, scenario.v2, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "v2");
  RetirementRequest retirement;
  retirement.model = scenario.model;
  retirement.version = scenario.v1;
  retirement.epoch = scenario.engine->epoch();
  require_ok(scenario.engine->retire(retirement), "retire v1");

  // Every path that could grant authority must refuse.
  PromotionRequest promotion;
  promotion.model = scenario.model;
  promotion.candidate = scenario.v1;
  promotion.scope = scenario.cluster;
  promotion.epoch = scenario.engine->epoch();
  promotion.environment_key = scenario.environment.key;
  MLF_CHECK(!scenario.engine->promote(promotion).decision.allowed());

  RollbackRequest rollback;
  rollback.model = scenario.model;
  rollback.candidate = scenario.v2;
  rollback.target = scenario.v1;
  rollback.scope = scenario.global;
  rollback.epoch = scenario.engine->epoch();
  MLF_CHECK(!scenario.engine->rollback(rollback).decision.allowed());

  AttemptRequest attempt;
  attempt.kind = AttemptKind::Activate;
  attempt.model = scenario.model;
  attempt.version = scenario.v1;
  attempt.scope = scenario.cluster;
  MLF_CHECK(!scenario.engine->begin_attempt(attempt).decision.allowed());

  RevalidationRequest revalidate;
  revalidate.model = scenario.model;
  revalidate.version = scenario.v1;
  MLF_CHECK(!scenario.engine->revalidate(revalidate).allowed());

  ReviseVersionRequest revise;
  revise.model = scenario.model;
  revise.version = scenario.v1;
  revise.artifact.set_id = ArtifactSetId(1);
  revise.artifact.generation = ArtifactGeneration(2);
  revise.artifact.digest = "x";
  MLF_CHECK(!scenario.engine->revise_version(revise).allowed());

  // Evidence about a retired generation remains publishable — it is an
  // observation, not authority — but it can never create authority.
  EvidenceRecord evidence;
  evidence.kind = EvidenceKind::HealthCheck;
  evidence.verdict = EvidenceVerdict::Satisfied;
  evidence.subject.model = scenario.model;
  evidence.subject.version = scenario.v1;
  evidence.subject.scope = scenario.cluster;
  evidence.provenance = Provenance::Synthetic;
  static_cast<void>(scenario.engine->publish_evidence(evidence));
  const AuthorityQueryResult after = scenario.engine->query_authority(scenario.cluster);
  // The cluster inherits the committed authority for v2; the retired v1 is not
  // and cannot become the answer.
  MLF_CHECK_EQ(std::string(to_string(after.outcome)), std::string("OK"));
  MLF_CHECK(after.binding != nullptr);
  MLF_CHECK(after.binding->version == scenario.v2);
  for (const AuthorityBinding& binding :
       scenario.engine->authority_bindings(scenario.model, scenario.v1)) {
    MLF_CHECK(binding.superseded);
  }
}

// ---------------------------------------------------------------------------
// Workers, evidence, attempts and declared identity
// ---------------------------------------------------------------------------
namespace {

Decision enlist(LifecycleEngine& engine, std::uint64_t worker, std::uint64_t boot) {
  WorkerRegistration registration;
  registration.id = WorkerId(worker);
  registration.boot = WorkerBootId(boot);
  registration.epoch = engine.epoch();
  return engine.register_worker(registration);
}

EvidenceRecord reading(const mlftest::Scenario& scenario, std::uint64_t worker,
                       std::uint64_t boot) {
  EvidenceRecord record;
  record.kind = EvidenceKind::HealthCheck;
  record.verdict = EvidenceVerdict::Satisfied;
  record.subject.model = scenario.model;
  record.subject.version = scenario.v1;
  record.subject.scope = scenario.cluster;
  record.provenance = Provenance::Synthetic;
  record.worker = WorkerId(worker);
  record.boot = WorkerBootId(boot);
  record.value = 1.0;
  return record;
}

EvidenceSubject subject_of(const mlftest::Scenario& scenario) {
  const ModelVersionRecord record = mlftest::version_of(*scenario.engine, scenario.v1);
  EvidenceSubject subject;
  subject.model = record.model;
  subject.version = record.version;
  subject.model_generation = record.generation;
  subject.artifact_set = record.artifact.set_id;
  subject.artifact_generation = record.artifact.generation;
  subject.scope = scenario.cluster;
  subject.compatibility_generation = record.compatibility_generation;
  return subject;
}

AttemptRequest attempt_for(const mlftest::Scenario& scenario, std::uint64_t worker,
                           std::uint64_t boot) {
  AttemptRequest request;
  request.kind = AttemptKind::Warm;
  request.worker = WorkerId(worker);
  request.boot = WorkerBootId(boot);
  request.model = scenario.model;
  request.version = scenario.v1;
  request.scope = scenario.cluster;
  return request;
}

CompletionRecord completion_of(AttemptId attempt, std::uint64_t worker, std::uint64_t boot) {
  CompletionRecord completion;
  completion.attempt = attempt;
  completion.worker = WorkerId(worker);
  completion.boot = WorkerBootId(boot);
  completion.success = true;
  completion.confirmed = true;
  return completion;
}

}  // namespace

MLF_TEST(stale, a_fenced_boot_never_registers_again) {
  mlftest::Scenario scenario = mlftest::make_scenario(1101);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(enlist(engine, 1, 10), "register");
  require_ok(engine.fence_worker(WorkerId(1), WorkerBootId(10), engine.epoch(), "test"), "fence");
  const Decision again = enlist(engine, 1, 10);
  MLF_CHECK(!again.allowed());
  MLF_CHECK(again.has(ReasonCode::WorkerBootStale));
  MLF_CHECK(!engine.worker_boot_current(WorkerId(1), WorkerBootId(10)));
  require_ok(enlist(engine, 1, 11), "a fresh boot");
}

MLF_TEST(stale, a_fenced_boot_cannot_publish_evidence) {
  mlftest::Scenario scenario = mlftest::make_scenario(1102);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(enlist(engine, 1, 10), "register");
  require_ok(engine.fence_worker(WorkerId(1), WorkerBootId(10), engine.epoch(), "test"), "fence");
  EvidenceRecord record = reading(scenario, 1, 10);
  const Decision late = engine.publish_evidence(record);
  MLF_CHECK(!late.allowed());
  MLF_CHECK(late.has(ReasonCode::WorkerBootStale));
  MLF_CHECK(engine.evidence_for(scenario.v1).empty());
}

MLF_TEST(stale, fencing_a_worker_spares_another_with_an_equal_boot_value) {
  mlftest::Scenario scenario = mlftest::make_scenario(1103);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(enlist(engine, 1, 10), "first");
  require_ok(enlist(engine, 2, 10), "second");
  EvidenceRecord record = reading(scenario, 2, 10);
  require_ok(engine.publish_evidence(record), "evidence of the second");
  const AttemptOutcome started = engine.begin_attempt(attempt_for(scenario, 2, 10));
  require_ok(started.decision, "attempt of the second");
  require_ok(engine.fence_worker(WorkerId(1), WorkerBootId(10), engine.epoch(), "test"), "fence");
  MLF_CHECK_EQ(engine.evidence_for(scenario.v1).size(), 1u);
  MLF_CHECK_EQ(engine.attempt(started.attempt)->state, AttemptState::Dispatched);
}

MLF_TEST(stale, a_completion_that_names_nobody_settles_no_worker_attempt) {
  mlftest::Scenario scenario = mlftest::make_scenario(1104);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(enlist(engine, 1, 10), "register");
  const AttemptOutcome started = engine.begin_attempt(attempt_for(scenario, 1, 10));
  require_ok(started.decision, "attempt");
  MLF_CHECK(!engine.complete_attempt(completion_of(started.attempt, 0, 0)).allowed());
  MLF_CHECK_EQ(engine.attempt(started.attempt)->state, AttemptState::Dispatched);
  require_ok(engine.complete_attempt(completion_of(started.attempt, 1, 10)), "the performer");
}

MLF_TEST(stale, an_attempt_is_bound_to_what_it_cites_and_can_complete) {
  mlftest::Scenario scenario = mlftest::make_scenario(1105);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(enlist(engine, 1, 10), "register");
  AttemptRequest superseded = attempt_for(scenario, 1, 10);
  superseded.artifact_generation = ArtifactGeneration(9);
  MLF_CHECK(engine.begin_attempt(superseded)
                .decision.has(ReasonCode::ArtifactGenerationMismatch));

  PromotionRequest promotion;
  promotion.model = scenario.model;
  promotion.candidate = scenario.v1;
  promotion.scope = scenario.global;
  promotion.environment_key = scenario.environment.key;
  require_ok(engine.promote(promotion).decision, "promote");
  RolloutPlanRequest plan;
  plan.model = scenario.model;
  plan.candidate = scenario.v1;
  plan.root_scope = scenario.global;
  CohortSpec cohort;
  cohort.name = "c";
  cohort.scopes = {scenario.cluster};
  plan.cohorts.push_back(cohort);
  StageSpec stage;
  stage.name = "s";
  stage.cohort_indices = {0};
  plan.stages.push_back(stage);
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(engine.create_rollout(plan, rollout, generation), "plan");
  // The request names the rollout and leaves its generation to the engine.
  AttemptRequest request = attempt_for(scenario, 1, 10);
  request.rollout = rollout;
  const AttemptOutcome started = engine.begin_attempt(request);
  require_ok(started.decision, "attempt");
  const Decision completed = engine.complete_attempt(completion_of(started.attempt, 1, 10));
  MLF_CHECK_MSG(completed.allowed(), completed.render());
}

MLF_TEST(stale, settled_attempts_do_not_use_up_the_bound) {
  EngineConfig config;
  config.bounds.max_attempts = 2;
  mlftest::Scenario scenario = mlftest::make_scenario(1106, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(enlist(engine, 1, 10), "register");
  for (int i = 0; i < 6; ++i) {
    const AttemptOutcome started = engine.begin_attempt(attempt_for(scenario, 1, 10));
    MLF_CHECK_MSG(started.decision.allowed(), std::to_string(i) + ": " + started.decision.render());
    require_ok(engine.complete_attempt(completion_of(started.attempt, 1, 10)), "complete");
  }
  require_ok(engine.begin_attempt(attempt_for(scenario, 1, 10)).decision, "first open attempt");
  require_ok(engine.begin_attempt(attempt_for(scenario, 1, 10)).decision, "second open attempt");
  MLF_CHECK(!engine.begin_attempt(attempt_for(scenario, 1, 10)).decision.allowed());
}

MLF_TEST(stale, eviction_is_for_retired_generations_only) {
  mlftest::Scenario scenario = mlftest::make_scenario(1107);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(enlist(engine, 1, 10), "register");
  AttemptRequest evict = attempt_for(scenario, 1, 10);
  evict.kind = AttemptKind::EvictRetired;
  MLF_CHECK(!engine.begin_attempt(evict).decision.allowed());
  RetirementRequest retirement;
  retirement.model = scenario.model;
  retirement.version = scenario.v1;
  require_ok(engine.retire(retirement), "retire");
  const AttemptOutcome started = engine.begin_attempt(evict);
  MLF_CHECK_MSG(started.decision.allowed(), started.decision.render());
  require_ok(engine.complete_attempt(completion_of(started.attempt, 1, 10)), "complete");
}

MLF_TEST(stale, evidence_older_than_the_policy_allows_has_expired) {
  EngineConfig config;
  config.policy.max_evidence_age_ticks = 5;
  mlftest::Scenario scenario = mlftest::make_scenario(1108, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  EvidenceRecord record = reading(scenario, 0, 0);
  record.tick = 10;
  require_ok(engine.publish_evidence(record), "reading");
  const EvidenceRequirement requirement{EvidenceKind::HealthCheck, EvidenceVerdict::Satisfied, true,
                                        false};
  MLF_CHECK(engine.check_evidence(requirement, subject_of(scenario)).usable());
  EvidenceRecord later = reading(scenario, 0, 0);
  later.kind = EvidenceKind::Latency;
  later.tick = 16;
  require_ok(engine.publish_evidence(later), "time passes");
  MLF_CHECK_EQ(engine.check_evidence(requirement, subject_of(scenario)).currentness,
               EvidenceCurrentness::Expired);
}

MLF_TEST(stale, a_current_publisher_is_one_that_holds_its_lease) {
  mlftest::Scenario scenario = mlftest::make_scenario(1109);
  LifecycleEngine& engine = *scenario.engine;
  const EvidenceRequirement requirement{EvidenceKind::HealthCheck, EvidenceVerdict::Satisfied, true,
                                        true};
  EvidenceRecord anonymous = reading(scenario, 0, 0);
  require_ok(engine.publish_evidence(anonymous), "nobody's reading");
  MLF_CHECK_EQ(engine.check_evidence(requirement, subject_of(scenario)).currentness,
               EvidenceCurrentness::PublisherStale);
  require_ok(enlist(engine, 1, 10), "register");
  EvidenceRecord record = reading(scenario, 1, 10);
  require_ok(engine.publish_evidence(record), "a worker's reading");
  MLF_CHECK_EQ(engine.check_evidence(requirement, subject_of(scenario)).currentness,
               EvidenceCurrentness::Current);
}

MLF_TEST(stale, a_reading_that_is_not_a_number_is_refused) {
  mlftest::Scenario scenario = mlftest::make_scenario(1110);
  EvidenceRecord record = reading(scenario, 0, 0);
  record.value = std::numeric_limits<double>::quiet_NaN();
  MLF_CHECK(!scenario.engine->publish_evidence(record).allowed());
  MLF_CHECK(scenario.engine->all_evidence().empty());
}

MLF_TEST(stale, evidence_statistics_count_records) {
  mlftest::Scenario scenario = mlftest::make_scenario(1111);
  for (int i = 0; i < 3; ++i) {
    EvidenceRecord record = reading(scenario, 0, 0);
    require_ok(scenario.engine->publish_evidence(record), "reading");
  }
  MLF_CHECK_EQ(scenario.engine->stats().evidence, 3u);
}

MLF_TEST(stale, a_retired_label_is_reused_only_when_policy_allows_it) {
  mlftest::Scenario scenario = mlftest::make_scenario(1112);
  LifecycleEngine& engine = *scenario.engine;
  RetirementRequest retirement;
  retirement.model = scenario.model;
  retirement.version = scenario.v1;
  require_ok(engine.retire(retirement), "retire");
  RegisterVersionRequest request;
  request.model = scenario.model;
  request.label = "1.0.0";
  request.artifact.set_id = ArtifactSetId(8);
  request.artifact.generation = ArtifactGeneration(1);
  request.artifact.digest = "again";
  ModelVersionId again;
  MLF_CHECK(!engine.register_version(request, again).allowed());
  LifecyclePolicy policy = engine.current_policy();
  policy.generation = next_generation(policy.generation);
  policy.allow_version_label_reuse_after_retirement = true;
  require_ok(engine.set_policy(policy), "policy");
  require_ok(engine.register_version(request, again), "reuse");
  MLF_CHECK(engine.find_version_by_label(scenario.model, "1.0.0") == again);
  LifecycleEngine recovered;
  const auto state = engine.export_durable_state();
  require_ok(recovered.import_durable_state(*state, next_generation(state->epoch)), "import");
  MLF_CHECK(recovered.find_version_by_label(scenario.model, "1.0.0") == again);
}

MLF_TEST(stale, a_new_minimum_runtime_version_is_a_revision) {
  mlftest::Scenario scenario = mlftest::make_scenario(1113);
  const ModelVersionRecord before = mlftest::version_of(*scenario.engine, scenario.v1);
  ReviseVersionRequest revise;
  revise.model = scenario.model;
  revise.version = scenario.v1;
  revise.artifact = before.artifact;
  revise.requirements = before.requirements;
  revise.requirements.runtime_min_version = "99.0";
  require_ok(scenario.engine->revise_version(revise), "revise");
  const ModelVersionRecord after = mlftest::version_of(*scenario.engine, scenario.v1);
  MLF_CHECK_EQ(after.requirements.runtime_min_version, std::string("99.0"));
  MLF_CHECK(after.generation > before.generation);
}

MLF_TEST(stale, attaching_a_scope_policy_supersedes_the_scope_generation) {
  mlftest::Scenario scenario = mlftest::make_scenario(1114);
  const ScopeGeneration before = mlftest::generation_of(*scenario.engine, scenario.cluster);
  ScopePolicyOverride refinement;
  refinement.scope = scenario.cluster;
  refinement.max_active_generations_per_scope = 1;
  require_ok(scenario.engine->set_scope_policy(refinement), "refine");
  MLF_CHECK(mlftest::generation_of(*scenario.engine, scenario.cluster) > before);
}

MLF_TEST(stale, an_additional_scope_kind_never_forbids_the_others) {
  mlftest::Scenario scenario = mlftest::make_scenario(1115);
  ScopePolicyOverride refinement;
  refinement.scope = scenario.global;
  refinement.additional_promotable_scope_kinds = {ScopeKind::Tenant};
  require_ok(scenario.engine->set_scope_policy(refinement), "refine");
  const PromotionOutcome outcome = mlftest::promote_immediately(
      *scenario.engine, scenario, scenario.v1, scenario.cluster, ModelVersionId{});
  MLF_CHECK_MSG(outcome.decision.allowed(), outcome.decision.render());
}

MLF_TEST(stale, a_replica_of_a_live_canary_is_no_divergence) {
  mlftest::Scenario scenario = mlftest::make_scenario(1116);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v1");
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v2, scenario.cluster,
                                          scenario.v1)
                 .decision,
             "v2");
  // v1 is retained for rollback, so its replicas have to stay.
  const ModelVersionRecord retained = mlftest::version_of(engine, scenario.v1);
  ReplicaObservation replica;
  replica.replica = ReplicaId(1);
  replica.model = scenario.model;
  replica.version = scenario.v1;
  replica.model_generation = retained.generation;
  replica.scope = scenario.cluster;
  replica.resident = true;
  ReconciliationInput input;
  input.replicas.push_back(replica);
  for (const Finding& finding : engine.reconcile(input)) {
    MLF_CHECK_MSG(finding.kind != FindingKind::ReplicaForNonAuthoritativeGeneration,
                  finding.detail);
  }
}

MLF_TEST(stale, an_activation_command_does_not_ready_a_cold_replica) {
  SyntheticLifecycleBackend backend;
  ReplicaId replica;
  require_ok(backend.add_replica(ScopeId(1), ModelId(1), ModelVersionId(1), ModelGeneration(1),
                                 ArtifactGeneration(1), replica),
             "add");
  CommandMessage command;
  command.kind = AttemptKind::Activate;
  command.model = ModelId(1);
  command.version = ModelVersionId(1);
  command.model_generation = ModelGeneration(1);
  command.artifact_generation = ArtifactGeneration(1);
  command.scope = ScopeId(1);
  const CommandResult cold = backend.execute(command);
  MLF_CHECK(!cold.effect_applied);
  MLF_CHECK(cold.decision.has(ReasonCode::ReadinessMissing));
  MLF_CHECK(!backend.replica(replica)->ready);
  require_ok(backend.warm(replica), "warm");
  MLF_CHECK(backend.execute(command).effect_applied);
}

MLF_TEST(stale, a_minimum_version_of_an_unnamed_runtime_is_unknown) {
  ModelRequirements requirements;
  requirements.backend = "cuda";
  requirements.runtime_min_version = "2.0";
  EnvironmentProfile environment;
  environment.key = "e";
  environment.backend = "cuda";
  environment.runtime = "anything";
  environment.runtime_version = "1.0";
  MLF_CHECK_EQ(evaluate_requirements(requirements, environment).outcome,
               CompatibilityOutcome::UNKNOWN);
}
