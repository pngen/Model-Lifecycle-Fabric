// Rollout hardening: supersession, duplicates, skips and rollback races.
#include <limits>
#include <string>
#include <vector>

#include "mlf/engine.hpp"

#include "mlf_test.hpp"
#include "scenario.hpp"

using namespace mlf;
using mlftest::require_ok;

namespace {

struct Staged {
  mlftest::Scenario scenario;
  PromotionOutcome promotion{};
  RolloutId rollout{};
  RolloutGeneration generation{};
};

bool build_staged(Staged& out, std::uint64_t seed) {
  out.scenario = mlftest::make_scenario(seed);
  const ModelVersionRecord candidate = mlftest::version_of(*out.scenario.engine, out.scenario.v2);
  PromotionRequest promotion;
  promotion.model = candidate.model;
  promotion.candidate = candidate.version;
  promotion.scope = out.scenario.global;
  promotion.epoch = out.scenario.engine->epoch();
  promotion.environment_key = out.scenario.environment.key;
  promotion.strategy = RolloutStrategy::Canary;
  promotion.rollback_target = out.scenario.v1;
  out.promotion = out.scenario.engine->promote(promotion);
  if (!out.promotion.decision.allowed()) return false;

  RolloutPlanRequest plan;
  plan.model = candidate.model;
  plan.candidate = candidate.version;
  plan.root_scope = out.scenario.global;
  plan.promotion = out.promotion.promotion;
  plan.rollback_target = out.scenario.v1;
  CohortSpec canary;
  canary.name = "canary";
  canary.scopes = {out.scenario.cluster};
  plan.cohorts.push_back(canary);
  CohortSpec fleet;
  fleet.name = "fleet";
  fleet.scopes = {out.scenario.global};
  plan.cohorts.push_back(fleet);
  Criterion health;
  health.kind = EvidenceKind::HealthCheck;
  health.comparison = CriterionComparison::AtLeast;
  health.threshold = 0.9;
  StageSpec first;
  first.name = "canary";
  first.cohort_indices = {0};
  first.acceptance.push_back(health);
  plan.stages.push_back(first);
  StageSpec second;
  second.name = "fleet";
  second.cohort_indices = {1};
  second.acceptance.push_back(health);
  plan.stages.push_back(second);
  return out.scenario.engine->create_rollout(plan, out.rollout, out.generation).allowed();
}

RolloutProgressRequest progress_for(const Staged& staged) {
  const RolloutPlan plan = *staged.scenario.engine->rollout(staged.rollout);
  RolloutProgressRequest request;
  request.rollout = staged.rollout;
  request.rollout_generation = staged.generation;
  request.stage = plan.stage_entered ? plan.stages[plan.current_stage_index].id : RolloutStageId{};
  request.stage_generation = plan.current_stage_generation;
  request.epoch = staged.scenario.engine->epoch();
  return request;
}

}  // namespace

MLF_TEST(rollout_adversarial, advancing_a_stage_that_was_never_entered_is_refused) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 231));
  RolloutProgressRequest request = progress_for(staged);
  const Decision decision = staged.scenario.engine->advance_stage(request);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::StageOrderViolation));
}

MLF_TEST(rollout_adversarial, failing_a_stage_that_was_never_entered_is_refused) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 232));
  RolloutProgressRequest request = progress_for(staged);
  const Decision decision = staged.scenario.engine->fail_stage(request);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::StageOrderViolation));
}

MLF_TEST(rollout_adversarial, a_duplicate_stage_completion_is_refused) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 233));
  RolloutProgressRequest begin = progress_for(staged);
  require_ok(staged.scenario.engine->begin_rollout(begin), "begin");

  const RolloutPlan entered = *staged.scenario.engine->rollout(staged.rollout);
  const ModelVersionRecord candidate = mlftest::version_of(*staged.scenario.engine, staged.scenario.v2);
  require_ok(mlftest::publish_stage_evidence(*staged.scenario.engine, candidate, entered,
                                             staged.scenario.cluster, EvidenceKind::HealthCheck,
                                             EvidenceVerdict::Satisfied, 0.99),
             "evidence");

  RolloutProgressRequest first = progress_for(staged);
  require_ok(staged.scenario.engine->advance_stage(first), "advance");
  const Decision replay = staged.scenario.engine->advance_stage(first);
  MLF_CHECK(!replay.allowed());
}

MLF_TEST(rollout_adversarial, a_skipped_stage_is_detected) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 234));
  RolloutProgressRequest begin = progress_for(staged);
  require_ok(staged.scenario.engine->begin_rollout(begin), "begin");

  const RolloutPlan plan = *staged.scenario.engine->rollout(staged.rollout);
  RolloutProgressRequest future;
  future.rollout = staged.rollout;
  future.rollout_generation = staged.generation;
  future.stage = plan.stages[1].id;  // the stage that has not been entered
  future.stage_generation = plan.current_stage_generation;
  future.epoch = staged.scenario.engine->epoch();
  const Decision decision = staged.scenario.engine->advance_stage(future);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::StageOrderViolation));
}

MLF_TEST(rollout_adversarial, a_rollback_after_a_failed_canary_stops_further_progress) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 235));
  RolloutProgressRequest begin = progress_for(staged);
  require_ok(staged.scenario.engine->begin_rollout(begin), "begin");

  const RolloutPlan entered = *staged.scenario.engine->rollout(staged.rollout);
  const ModelVersionRecord candidate = mlftest::version_of(*staged.scenario.engine, staged.scenario.v2);
  require_ok(mlftest::publish_stage_evidence(*staged.scenario.engine, candidate, entered,
                                             staged.scenario.cluster, EvidenceKind::HealthCheck,
                                             EvidenceVerdict::Satisfied, 0.99),
             "evidence");
  RolloutProgressRequest advance = progress_for(staged);
  require_ok(staged.scenario.engine->advance_stage(advance), "advance to fleet stage");

  RollbackRequest rollback;
  rollback.model = staged.scenario.model;
  rollback.candidate = staged.scenario.v2;
  rollback.target = staged.scenario.v1;
  rollback.rollout = staged.rollout;
  rollback.rollout_generation = staged.generation;
  rollback.scope = staged.scenario.global;
  rollback.epoch = staged.scenario.engine->epoch();
  const RollbackOutcome outcome = staged.scenario.engine->rollback(rollback);
  MLF_CHECK(outcome.decision.allowed());

  const RolloutPlan after = *staged.scenario.engine->rollout(staged.rollout);
  MLF_CHECK(!after.live());
  MLF_CHECK(!after.last_rollback.valid() == false);

  // A late canary success cannot re-promote the candidate.
  RolloutProgressRequest late = progress_for(staged);
  late.stage = after.stages[0].id;
  const Decision refused = staged.scenario.engine->advance_stage(late);
  MLF_CHECK(!refused.allowed());

  MLF_CHECK_EQ(staged.scenario.engine->query_authority(staged.scenario.global).binding->version.raw(),
               staged.scenario.v1.raw());
}

MLF_TEST(rollout_adversarial, a_second_live_plan_for_the_same_candidate_is_refused) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 236));

  RolloutPlanRequest plan;
  const ModelVersionRecord candidate = mlftest::version_of(*staged.scenario.engine, staged.scenario.v2);
  plan.model = candidate.model;
  plan.candidate = candidate.version;
  plan.root_scope = staged.scenario.global;
  plan.promotion = staged.promotion.promotion;
  plan.rollback_target = staged.scenario.v1;
  plan.max_blast_radius_percent = 100;
  CohortSpec cohort;
  cohort.name = "everything";
  cohort.scopes = {staged.scenario.global};
  cohort.traffic_percent = 100;
  plan.cohorts.push_back(cohort);
  StageSpec stage;
  stage.name = "s";
  stage.cohort_indices = {0};
  plan.stages.push_back(stage);
  RolloutId rollout;
  RolloutGeneration generation;
  const Decision decision = staged.scenario.engine->create_rollout(plan, rollout, generation);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::PromotionCommitDuplicate));
}

MLF_TEST(rollout_adversarial, two_stale_epochs_cannot_promote) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 237));
  CoordinatorEpoch advanced;
  require_ok(staged.scenario.engine->advance_epoch(staged.scenario.engine->epoch(), advanced),
             "advance epoch");

  RegisterVersionRequest request;
  request.model = staged.scenario.model;
  request.label = "9.0.0";
  request.artifact.set_id = ArtifactSetId(90);
  request.artifact.generation = ArtifactGeneration(1);
  request.artifact.digest = "late";
  request.requirements = mlftest::version_of(*staged.scenario.engine, staged.scenario.v2).requirements;
  request.provenance = Provenance::Synthetic;
  ModelVersionId v9;
  require_ok(staged.scenario.engine->register_version(request, v9), "register");
  require_ok(staged.scenario.engine->publish_compatibility(v9, staged.scenario.environment,
                                                           CompatibilityOutcome::COMPATIBLE, "x",
                                                           Provenance::Synthetic),
             "compat");

  PromotionRequest promotion;
  promotion.model = staged.scenario.model;
  promotion.candidate = v9;
  promotion.scope = staged.scenario.global;
  promotion.epoch = CoordinatorEpoch(1);
  promotion.environment_key = staged.scenario.environment.key;
  promotion.rollback_target = staged.scenario.v1;
  const Decision decision = staged.scenario.engine->promote(promotion).decision;
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::CoordinatorEpochStale));
}

MLF_TEST(rollout_adversarial, a_candidate_that_dies_before_the_canary_cannot_begin) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 238));
  // Withdraw the evidence the stage needs before it can start.
  const RolloutPlan plan = *staged.scenario.engine->rollout(staged.rollout);
  RolloutProgressRequest begin;
  begin.rollout = staged.rollout;
  begin.rollout_generation = staged.generation;
  begin.epoch = staged.scenario.engine->epoch();

  // Revise the candidate: the plan bindings are now stale, so entry fails.
  const ModelVersionRecord candidate = mlftest::version_of(*staged.scenario.engine, staged.scenario.v2);
  ReviseVersionRequest revise;
  revise.model = staged.scenario.model;
  revise.version = staged.scenario.v2;
  revise.expected_generation = candidate.generation;
  revise.artifact.set_id = candidate.artifact.set_id;
  revise.artifact.generation = ArtifactGeneration(candidate.artifact.generation.raw() + 1);
  revise.artifact.digest = "post-plan";
  revise.requirements = candidate.requirements;
  require_ok(staged.scenario.engine->revise_version(revise), "revise");

  const Decision decision = staged.scenario.engine->begin_rollout(begin);
  MLF_CHECK(!decision.allowed());
  static_cast<void>(plan);
}

MLF_TEST(rollout_adversarial, stage_entry_with_a_stale_plan_binding_is_refused) {
  Staged staged;
  MLF_CHECK(build_staged(staged, 239));
  LifecyclePolicy policy = staged.scenario.engine->current_policy();
  policy.generation = next_generation(policy.generation);
  require_ok(staged.scenario.engine->set_policy(policy), "policy change");

  RolloutProgressRequest begin;
  begin.rollout = staged.rollout;
  begin.rollout_generation = staged.generation;
  begin.epoch = staged.scenario.engine->epoch();
  const Decision decision = staged.scenario.engine->begin_rollout(begin);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::RolloutPlanStale));
  static_cast<void>(policy);
}

// ---------------------------------------------------------------------------
// The contract of failures, rollbacks and replacements
// ---------------------------------------------------------------------------
namespace {

RolloutProgressRequest progress_of(const LifecycleEngine& engine, RolloutId rollout) {
  const RolloutPlan plan = *engine.rollout(rollout);
  RolloutProgressRequest request;
  request.rollout = plan.id;
  request.rollout_generation = plan.generation;
  if (plan.stage_entered) {
    request.stage = plan.stages[plan.current_stage_index].id;
    request.stage_generation = plan.current_stage_generation;
  }
  request.epoch = engine.epoch();
  return request;
}

ModelVersionId add_version(const mlftest::Scenario& scenario, const std::string& label) {
  RegisterVersionRequest request;
  request.model = scenario.model;
  request.label = label;
  request.artifact.set_id = ArtifactSetId(50);
  request.artifact.generation = ArtifactGeneration(1);
  request.artifact.digest = "artifact-" + label;
  request.requirements = mlftest::version_of(*scenario.engine, scenario.v1).requirements;
  request.provenance = Provenance::Synthetic;
  ModelVersionId version;
  require_ok(scenario.engine->register_version(request, version), "register version");
  require_ok(scenario.engine->publish_compatibility(version, scenario.environment,
                                                    CompatibilityOutcome::COMPATIBLE, "test",
                                                    Provenance::Synthetic),
             "publish compatibility");
  return version;
}

/// A plan with one stage per entry; each stage moves exactly that scope.
RolloutPlanRequest plan_over(const LifecycleEngine& engine, ModelVersionId candidate,
                             ModelVersionId target, ScopeId root,
                             const std::vector<ScopeId>& scopes) {
  const ModelVersionRecord record = mlftest::version_of(engine, candidate);
  RolloutPlanRequest plan;
  plan.model = record.model;
  plan.candidate = candidate;
  plan.root_scope = root;
  plan.promotion = record.last_promotion;
  plan.rollback_target = target;
  for (std::size_t i = 0; i < scopes.size(); ++i) {
    CohortSpec cohort;
    cohort.name = "cohort-" + std::to_string(i);
    cohort.scopes = {scopes[i]};
    plan.cohorts.push_back(cohort);
    StageSpec stage;
    stage.name = "stage-" + std::to_string(i);
    stage.cohort_indices = {i};
    plan.stages.push_back(stage);
  }
  return plan;
}

PromotionOutcome promote_staged(const mlftest::Scenario& scenario, ModelVersionId candidate,
                                ScopeId scope, ModelVersionId target) {
  const ModelVersionRecord record = mlftest::version_of(*scenario.engine, candidate);
  PromotionRequest promotion;
  promotion.model = record.model;
  promotion.candidate = candidate;
  promotion.scope = scope;
  promotion.epoch = scenario.engine->epoch();
  promotion.environment_key = scenario.environment.key;
  promotion.strategy = RolloutStrategy::Canary;
  promotion.rollback_target = target;
  return scenario.engine->promote(promotion);
}

/// Promote, plan and enter the first stage.
RolloutId start_rollout(const mlftest::Scenario& scenario, RolloutPlanRequest plan) {
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(scenario.engine->create_rollout(plan, rollout, generation), "plan");
  require_ok(scenario.engine->begin_rollout(progress_of(*scenario.engine, rollout)), "begin");
  return rollout;
}

/// A failure criterion over the error rate, at least one half.
void fail_on_errors(RolloutPlanRequest& plan) {
  Criterion failure;
  failure.kind = EvidenceKind::ErrorRate;
  failure.comparison = CriterionComparison::AtLeast;
  failure.threshold = 0.5;
  for (StageSpec& stage : plan.stages) stage.failure.push_back(failure);
}

void report_errors(const LifecycleEngine& engine, LifecycleEngine& target, RolloutId rollout,
                   ScopeId scope, double value) {
  const RolloutPlan plan = *engine.rollout(rollout);
  require_ok(mlftest::publish_stage_evidence(target, mlftest::version_of(engine, plan.candidate),
                                             plan, scope, EvidenceKind::ErrorRate,
                                             EvidenceVerdict::Satisfied, value),
             "error rate");
}

/// Version identity serving a scope, or zero.
std::uint64_t serving(const LifecycleEngine& engine, ScopeId scope) {
  const AuthorityQueryResult answer = engine.query_authority(scope);
  return answer.binding != nullptr ? answer.binding->version.raw() : 0;
}

RollbackRequest rollback_of(const mlftest::Scenario& scenario, ModelVersionId candidate,
                            ModelVersionId target, ScopeId scope) {
  RollbackRequest request;
  request.model = scenario.model;
  request.candidate = candidate;
  request.target = target;
  request.scope = scope;
  request.epoch = scenario.engine->epoch();
  return request;
}

RetirementRequest retirement_of(const mlftest::Scenario& scenario, ModelVersionId version) {
  RetirementRequest request;
  request.model = scenario.model;
  request.version = version;
  request.epoch = scenario.engine->epoch();
  return request;
}

}  // namespace

MLF_TEST(rollout_adversarial, a_stale_caller_cannot_fail_a_stage) {
  mlftest::Scenario scenario = mlftest::make_scenario(1001);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutPlanRequest plan =
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster});
  fail_on_errors(plan);
  const RolloutId rollout = start_rollout(scenario, plan);
  report_errors(engine, engine, rollout, scenario.cluster, 0.9);
  RolloutProgressRequest request = progress_of(engine, rollout);
  CoordinatorEpoch next;
  require_ok(engine.advance_epoch(engine.epoch(), next), "epoch");
  // The criterion has tripped, but the request comes from a superseded epoch.
  const Decision decision = engine.advance_stage(request);
  MLF_CHECK(!decision.allowed());
  MLF_CHECK(decision.has(ReasonCode::CoordinatorEpochStale));
  MLF_CHECK(engine.rollout(rollout)->live());
  MLF_CHECK(!engine.rollout(rollout)->failed);
}

MLF_TEST(rollout_adversarial, a_finished_rollout_cannot_be_failed_afterwards) {
  mlftest::Scenario scenario = mlftest::make_scenario(1002);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutPlanRequest plan =
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster});
  fail_on_errors(plan);
  const RolloutId rollout = start_rollout(scenario, plan);
  report_errors(engine, engine, rollout, scenario.cluster, 0.1);
  const RolloutProgressRequest request = progress_of(engine, rollout);
  require_ok(engine.advance_stage(request), "complete");
  report_errors(engine, engine, rollout, scenario.cluster, 0.9);
  MLF_CHECK(!engine.advance_stage(request).allowed());
  MLF_CHECK(engine.rollout(rollout)->completed);
  MLF_CHECK(!engine.rollout(rollout)->failed);
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v2.raw());
}

MLF_TEST(rollout_adversarial, a_late_failure_leaves_committed_scopes_to_the_rollback_decision) {
  mlftest::Scenario scenario = mlftest::make_scenario(1003);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v1 serves the cluster");
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  const RolloutId rollout = start_rollout(
      scenario, plan_over(engine, scenario.v2, scenario.v1, scenario.global,
                          {scenario.cluster, scenario.tenant}));
  require_ok(engine.advance_stage(progress_of(engine, rollout)), "commit the cluster");
  require_ok(engine.fail_stage(progress_of(engine, rollout)), "fail the tenant stage");
  // The cluster still has an exact answer, and the decision can be carried out.
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v2.raw());
  MLF_CHECK(engine.query_authority(scenario.tenant).overlays.empty());
  const RollbackOutcome outcome =
      engine.rollback(rollback_of(scenario, scenario.v2, scenario.v1, scenario.cluster));
  MLF_CHECK_MSG(outcome.decision.allowed(), outcome.decision.render());
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v1.raw());
}

MLF_TEST(rollout_adversarial, an_automatic_rollback_restores_the_target_in_every_scope) {
  EngineConfig config;
  config.policy.allow_automatic_rollback = true;
  mlftest::Scenario scenario = mlftest::make_scenario(1004, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v1 serves the cluster");
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutPlanRequest plan = plan_over(engine, scenario.v2, scenario.v1, scenario.global,
                                      {scenario.cluster, scenario.tenant});
  fail_on_errors(plan);
  const RolloutId rollout = start_rollout(scenario, plan);
  report_errors(engine, engine, rollout, scenario.cluster, 0.1);
  require_ok(engine.advance_stage(progress_of(engine, rollout)), "commit the cluster");
  report_errors(engine, engine, rollout, scenario.tenant, 0.9);
  const Decision decision = engine.advance_stage(progress_of(engine, rollout));
  MLF_CHECK_EQ(decision.outcome(), OutcomeCode::ROLLBACK_ALLOWED);
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v1.raw());
  MLF_CHECK_EQ(serving(engine, scenario.tenant), scenario.v1.raw());
  MLF_CHECK_EQ(mlftest::version_of(engine, scenario.v2).state, LifecycleState::ROLLED_BACK);
  MLF_CHECK_EQ(mlftest::version_of(engine, scenario.v1).state, LifecycleState::CURRENT);
  MLF_CHECK(engine.rollout(rollout)->last_rollback.valid());
}

MLF_TEST(rollout_adversarial, generations_can_be_replaced_without_end) {
  mlftest::Scenario scenario = mlftest::make_scenario(1005);
  LifecycleEngine& engine = *scenario.engine;
  ModelVersionId serving_version;
  ModelVersionId retiring;
  for (int round = 0; round < 6; ++round) {
    const ModelVersionId candidate = add_version(scenario, "round-" + std::to_string(round));
    const PromotionOutcome promoted =
        promote_staged(scenario, candidate, scenario.global, serving_version);
    MLF_CHECK_MSG(promoted.decision.allowed(),
                  "round " + std::to_string(round) + ": " + promoted.decision.render());
    const RolloutId rollout = start_rollout(
        scenario,
        plan_over(engine, candidate, serving_version, scenario.global, {scenario.global}));
    require_ok(engine.advance_stage(progress_of(engine, rollout)), "complete");
    MLF_CHECK_EQ(serving(engine, scenario.global), candidate.raw());
    // The predecessor of the predecessor owes nothing to anybody any more.
    if (retiring.valid()) {
      const Decision retired = engine.retire(retirement_of(scenario, retiring));
      MLF_CHECK_MSG(retired.allowed(),
                    "round " + std::to_string(round) + ": " + retired.render());
    }
    retiring = serving_version;
    serving_version = candidate;
  }
}

MLF_TEST(rollout_adversarial, revalidating_a_canary_leaves_the_serving_generation_alone) {
  mlftest::Scenario scenario = mlftest::make_scenario(1006);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v1 serves the cluster");
  require_ok(promote_staged(scenario, scenario.v2, scenario.cluster, scenario.v1).decision, "promote");
  static_cast<void>(start_rollout(
      scenario,
      plan_over(engine, scenario.v2, scenario.v1, scenario.cluster, {scenario.cluster})));
  RevalidationRequest request;
  request.model = scenario.model;
  request.version = scenario.v2;
  static_cast<void>(engine.revalidate(request));
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v1.raw());
  MLF_CHECK(engine.query_authority(scenario.cluster).overlays.empty());
}

MLF_TEST(rollout_adversarial, a_rollback_that_cites_no_rollout_stops_the_live_one) {
  mlftest::Scenario scenario = mlftest::make_scenario(1007);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  const RolloutId rollout = start_rollout(
      scenario,
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster}));
  const RolloutProgressRequest late = progress_of(engine, rollout);
  require_ok(engine.rollback(rollback_of(scenario, scenario.v2, scenario.v1, scenario.cluster))
                 .decision,
             "rollback");
  MLF_CHECK(!engine.rollout(rollout)->live());
  MLF_CHECK(engine.rollout(rollout)->last_rollback.valid());
  MLF_CHECK(!engine.advance_stage(late).allowed());
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v1.raw());
}

MLF_TEST(rollout_adversarial, a_rollback_leaves_the_canary_of_another_model_alone) {
  EngineConfig config;
  config.policy.max_active_generations_per_scope = 4;
  mlftest::Scenario scenario = mlftest::make_scenario(1008, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v1");
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v2, scenario.cluster,
                                          scenario.v1)
                 .decision,
             "v2");
  ModelId other;
  require_ok(engine.register_model("other-model", "", Provenance::Synthetic, other), "model");
  mlftest::Scenario peer;
  RegisterVersionRequest request;
  request.model = other;
  request.label = "1";
  request.artifact.set_id = ArtifactSetId(9);
  request.artifact.generation = ArtifactGeneration(1);
  request.artifact.digest = "other";
  request.requirements = mlftest::version_of(engine, scenario.v1).requirements;
  ModelVersionId candidate;
  require_ok(engine.register_version(request, candidate), "version");
  require_ok(engine.publish_compatibility(candidate, scenario.environment,
                                          CompatibilityOutcome::COMPATIBLE, "x",
                                          Provenance::Synthetic),
             "compatibility");
  // The other model runs a canary under the generation that is rolled back.
  RolloutPlanRequest plan;
  require_ok(promote_staged(scenario, candidate, scenario.tenant, ModelVersionId{}).decision,
             "promote the other model");
  plan = plan_over(engine, candidate, ModelVersionId{}, scenario.cluster, {scenario.cluster});
  LifecyclePolicy relaxed = engine.current_policy();
  relaxed.generation = next_generation(relaxed.generation);
  relaxed.require_rollback_target = false;
  require_ok(engine.set_policy(relaxed), "policy");
  static_cast<void>(start_rollout(scenario, plan));
  MLF_CHECK_EQ(engine.query_authority(scenario.cluster).overlays.size(), 1u);
  require_ok(engine.rollback(rollback_of(scenario, scenario.v2, scenario.v1, scenario.cluster))
                 .decision,
             "rollback");
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v1.raw());
  MLF_CHECK_EQ(engine.query_authority(scenario.cluster).overlays.size(), 1u);
}

MLF_TEST(rollout_adversarial, an_incompatible_generation_is_no_rollback_target) {
  mlftest::Scenario scenario = mlftest::make_scenario(1009);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v2, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v2");
  require_ok(engine.publish_compatibility(scenario.v1, scenario.environment,
                                          CompatibilityOutcome::INCOMPATIBLE_RUNTIME, "moved on",
                                          Provenance::Synthetic),
             "v1 is incompatible now");
  const RollbackOutcome outcome =
      engine.rollback(rollback_of(scenario, scenario.v2, scenario.v1, scenario.cluster));
  MLF_CHECK(!outcome.decision.allowed());
  MLF_CHECK(outcome.decision.has(ReasonCode::RollbackTargetIncompatible));
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v2.raw());
  const ModelVersionId v3 = add_version(scenario, "3");
  MLF_CHECK(!promote_staged(scenario, v3, scenario.cluster, scenario.v1).decision.allowed());
}

MLF_TEST(rollout_adversarial, the_next_stage_is_not_entered_without_its_residency) {
  mlftest::Scenario scenario = mlftest::make_scenario(1010);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutPlanRequest plan = plan_over(engine, scenario.v2, scenario.v1, scenario.global,
                                      {scenario.cluster, scenario.tenant});
  plan.stages[1].require_residency_before_entry = true;
  const RolloutId rollout = start_rollout(scenario, plan);
  const Decision blocked = engine.advance_stage(progress_of(engine, rollout));
  MLF_CHECK(!blocked.allowed());
  MLF_CHECK(blocked.has(ReasonCode::ResidencyNotResident));
  MLF_CHECK_EQ(engine.rollout(rollout)->current_stage_index, 0u);
  require_ok(mlftest::publish_ready(engine, mlftest::version_of(engine, scenario.v2),
                                    scenario.tenant, EvidenceKind::ResidencyReady),
             "residency");
  require_ok(engine.advance_stage(progress_of(engine, rollout)), "advance");
}

MLF_TEST(rollout_adversarial, a_refused_stage_entry_changes_nothing) {
  EngineConfig config;
  config.policy.allow_split_traffic = false;
  mlftest::Scenario scenario = mlftest::make_scenario(1011, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.tenant,
                                          ModelVersionId{})
                 .decision,
             "v1 serves the tenant");
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  // The cluster is free, the tenant is not: the stage as a whole must be refused.
  RolloutPlanRequest plan = plan_over(engine, scenario.v2, scenario.v1, scenario.global,
                                      {scenario.cluster});
  plan.cohorts[0].scopes = {scenario.cluster, scenario.tenant};
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(engine.create_rollout(plan, rollout, generation), "plan");
  const Sequence before = engine.sequence();
  const Decision refused = engine.begin_rollout(progress_of(engine, rollout));
  MLF_CHECK(!refused.allowed());
  MLF_CHECK(refused.has(ReasonCode::PolicyDeniesCoexistence));
  MLF_CHECK_EQ(engine.sequence().raw(), before.raw());
  MLF_CHECK(!engine.rollout(rollout)->stage_entered);
  MLF_CHECK(engine.query_authority(scenario.cluster).overlays.empty());
  MLF_CHECK_EQ(mlftest::version_of(engine, scenario.v2).state, LifecycleState::CANARY_PENDING);
}

MLF_TEST(rollout_adversarial, the_generation_limit_holds_in_every_scope_a_stage_moves) {
  mlftest::Scenario scenario = mlftest::make_scenario(1012);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v1 serves the cluster");
  ScopePolicyOverride strict;
  strict.scope = scenario.cluster;
  strict.max_active_generations_per_scope = 1;
  require_ok(engine.set_scope_policy(strict), "one generation in the cluster");
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(engine.create_rollout(plan_over(engine, scenario.v2, scenario.v1, scenario.global,
                                             {scenario.cluster}),
                                   rollout, generation),
             "plan");
  const Decision refused = engine.begin_rollout(progress_of(engine, rollout));
  MLF_CHECK(!refused.allowed());
  MLF_CHECK(refused.has(ReasonCode::CoexistenceLimitExceeded));
}

MLF_TEST(rollout_adversarial, a_plan_cannot_replace_a_generation_without_a_rollback_target) {
  mlftest::Scenario scenario = mlftest::make_scenario(1013);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.cluster,
                                          ModelVersionId{})
                 .decision,
             "v1 serves the cluster");
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(engine.create_rollout(plan_over(engine, scenario.v2, ModelVersionId{},
                                             scenario.global, {scenario.cluster}),
                                   rollout, generation),
             "plan");
  const Decision refused = engine.begin_rollout(progress_of(engine, rollout));
  MLF_CHECK(!refused.allowed());
  MLF_CHECK(refused.has(ReasonCode::RollbackTargetRequired));
}

MLF_TEST(rollout_adversarial, a_plan_names_only_generations_that_exist) {
  mlftest::Scenario scenario = mlftest::make_scenario(1014);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutId rollout;
  RolloutGeneration generation;
  const Decision target = engine.create_rollout(
      plan_over(engine, scenario.v2, ModelVersionId(999), scenario.global, {scenario.cluster}),
      rollout, generation);
  MLF_CHECK(!target.allowed());
  MLF_CHECK(target.has(ReasonCode::RollbackTargetUnknown));
  RolloutPlanRequest plan =
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster});
  plan.previous = ModelVersionId(999);
  MLF_CHECK(!engine.create_rollout(plan, rollout, generation).allowed());
}

MLF_TEST(rollout_adversarial, the_ceiling_of_a_cohort_is_enforced_on_entry) {
  mlftest::Scenario scenario = mlftest::make_scenario(1015);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutPlanRequest plan =
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster});
  plan.cohorts[0].traffic_percent = 50;
  plan.cohorts[0].max_blast_radius_percent = 10;
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(engine.create_rollout(plan, rollout, generation), "plan");
  const Decision refused = engine.begin_rollout(progress_of(engine, rollout));
  MLF_CHECK(!refused.allowed());
  MLF_CHECK(refused.has(ReasonCode::BlastRadiusExceeded));
}

MLF_TEST(rollout_adversarial, a_finished_rollout_cannot_be_superseded) {
  mlftest::Scenario scenario = mlftest::make_scenario(1016);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  const RolloutId rollout = start_rollout(
      scenario,
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster}));
  require_ok(engine.advance_stage(progress_of(engine, rollout)), "complete");
  const Decision refused = engine.supersede_rollout(
      rollout, engine.rollout(rollout)->generation, engine.epoch(), "too late");
  MLF_CHECK(!refused.allowed());
  MLF_CHECK_EQ(serving(engine, scenario.cluster), scenario.v2.raw());
  MLF_CHECK_EQ(mlftest::version_of(engine, scenario.v2).state, LifecycleState::CURRENT);
}

MLF_TEST(rollout_adversarial, retiring_an_old_generation_does_not_stale_a_live_rollout) {
  EngineConfig config;
  config.policy.require_rollback_target = false;
  mlftest::Scenario scenario = mlftest::make_scenario(1017, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "v1");
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v2, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "v2");
  const ModelVersionId v3 = add_version(scenario, "3");
  require_ok(promote_staged(scenario, v3, scenario.global, scenario.v2).decision, "promote v3");
  const RolloutId rollout = start_rollout(
      scenario, plan_over(engine, v3, scenario.v2, scenario.global, {scenario.cluster}));
  require_ok(engine.retire(retirement_of(scenario, scenario.v1)), "retire v1");
  const Decision advanced = engine.advance_stage(progress_of(engine, rollout));
  MLF_CHECK_MSG(advanced.allowed(), advanced.render());
}

MLF_TEST(rollout_adversarial, stage_entry_checks_what_the_request_cites) {
  mlftest::Scenario scenario = mlftest::make_scenario(1018);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutId rollout;
  RolloutGeneration generation;
  require_ok(engine.create_rollout(plan_over(engine, scenario.v2, scenario.v1, scenario.global,
                                             {scenario.cluster, scenario.tenant}),
                                   rollout, generation),
             "plan");
  RolloutProgressRequest request = progress_of(engine, rollout);
  request.scope_generation = ScopeGeneration(77);
  MLF_CHECK(engine.begin_rollout(request).has(ReasonCode::ScopeGenerationMismatch));
  request = progress_of(engine, rollout);
  request.stage = engine.rollout(rollout)->stages[1].id;
  MLF_CHECK(engine.begin_rollout(request).has(ReasonCode::StageOrderViolation));
}

MLF_TEST(rollout_adversarial, a_plan_that_could_not_be_read_back_is_refused) {
  mlftest::Scenario scenario = mlftest::make_scenario(1019);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(promote_staged(scenario, scenario.v2, scenario.global, scenario.v1).decision, "promote");
  RolloutId rollout;
  RolloutGeneration generation;
  RolloutPlanRequest ceiling =
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster});
  ceiling.cohorts[0].max_blast_radius_percent = 200;
  MLF_CHECK(!engine.create_rollout(ceiling, rollout, generation).allowed());
  RolloutPlanRequest threshold =
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster});
  fail_on_errors(threshold);
  threshold.stages[0].failure[0].threshold = std::numeric_limits<double>::quiet_NaN();
  MLF_CHECK(!engine.create_rollout(threshold, rollout, generation).allowed());
  RolloutPlanRequest criteria =
      plan_over(engine, scenario.v2, scenario.v1, scenario.global, {scenario.cluster});
  Criterion health;
  criteria.stages[0].acceptance.assign(65, health);
  MLF_CHECK(!engine.create_rollout(criteria, rollout, generation).allowed());
}

MLF_TEST(rollout_adversarial, superseded_bindings_do_not_use_up_the_authority_bound) {
  EngineConfig config;
  config.policy.require_rollback_target = false;
  config.bounds.max_authority_bindings = 2;
  mlftest::Scenario scenario = mlftest::make_scenario(1020, 1024, config);
  LifecycleEngine& engine = *scenario.engine;
  for (const ModelVersionId version :
       {scenario.v1, scenario.v2, add_version(scenario, "3")}) {
    require_ok(mlftest::promote_immediately(engine, scenario, version, scenario.global,
                                            ModelVersionId{})
                   .decision,
               "global");
  }
  const ModelVersionId v4 = add_version(scenario, "4");
  const PromotionOutcome second =
      mlftest::promote_immediately(engine, scenario, v4, scenario.cluster, ModelVersionId{});
  MLF_CHECK_MSG(second.decision.allowed(), second.decision.render());
  // Two live bindings are the bound. The next scope is refused without a trace.
  const ModelVersionId v5 = add_version(scenario, "5");
  const Sequence before = engine.sequence();
  const LifecycleState state = mlftest::version_of(engine, v5).state;
  const PromotionOutcome third =
      mlftest::promote_immediately(engine, scenario, v5, scenario.tenant, ModelVersionId{});
  MLF_CHECK_EQ(third.decision.outcome(), OutcomeCode::BOUNDS_EXCEEDED);
  MLF_CHECK_EQ(engine.sequence().raw(), before.raw());
  MLF_CHECK_EQ(mlftest::version_of(engine, v5).state, state);
}

MLF_TEST(rollout_adversarial, an_answer_is_not_changed_by_what_happens_later) {
  mlftest::Scenario scenario = mlftest::make_scenario(1021);
  LifecycleEngine& engine = *scenario.engine;
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v1, scenario.global,
                                          ModelVersionId{})
                 .decision,
             "v1");
  const AuthorityQueryResult answer = engine.query_authority(scenario.global);
  MLF_CHECK(answer.binding != nullptr);
  const AuthorityBinding* const held = answer.binding;
  std::vector<AuthorityBinding> kept;
  // Later promotions supersede the binding and make its table grow.
  require_ok(mlftest::promote_immediately(engine, scenario, scenario.v2, scenario.global,
                                          scenario.v1)
                 .decision,
             "v2");
  const std::vector<AuthorityBinding> table = engine.all_authority_bindings();
  MLF_CHECK(table.size() > 1);
  MLF_CHECK(!answer.binding->superseded);
  MLF_CHECK_EQ(held->version.raw(), scenario.v1.raw());
}
