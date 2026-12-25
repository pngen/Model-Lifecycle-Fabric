// Backpressure: bounded queues reject explicitly and account the loss.
#include <algorithm>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mlf/client.hpp"
#include "mlf/coordinator.hpp"
#include "mlf/engine.hpp"
#include "mlf/worker.hpp"

#include "mlf_test.hpp"
#include "scenario.hpp"
#include "test_process_util.hpp"

using namespace mlf;
using mlftest::require_ok;

MLF_TEST(backpressure, the_frame_queue_is_bounded_and_accounts_rejections) {
  FrameQueue queue(3);
  Frame frame;
  frame.type = MessageType::HELLO;
  for (int i = 0; i < 3; ++i) MLF_CHECK(queue.push(frame) == ProtocolStatus::Ok);
  MLF_CHECK(queue.push(frame) == ProtocolStatus::TooManyPending);
  MLF_CHECK_EQ(queue.rejected(), 1u);
  MLF_CHECK_EQ(queue.size(), 3u);
  Frame popped;
  MLF_CHECK(queue.pop(popped));
  MLF_CHECK_EQ(queue.size(), 2u);
  MLF_CHECK(queue.push(frame) == ProtocolStatus::Ok);
}

MLF_TEST(backpressure, an_oversized_payload_is_refused_before_it_is_sent) {
  ProtocolLimits limits;
  limits.max_payload_bytes = 32;
  Frame frame;
  frame.type = MessageType::REGISTER_VERSION;
  frame.payload.assign(64, 0xAB);
  std::vector<std::uint8_t> encoded;
  MLF_CHECK(encode_frame(frame, limits, encoded) == ProtocolStatus::Oversized);
}

MLF_TEST(backpressure, an_oversized_reply_is_refused) {
  ProtocolLimits limits;
  limits.max_reasons = 2;
  Reply reply;
  reply.outcome = OutcomeCode::Rejected;
  for (int i = 0; i < 10; ++i) reply.add(ReasonCode::EvidenceMissing, "x");
  std::vector<std::uint8_t> payload;
  MLF_CHECK(encode(reply, limits, payload) == ProtocolStatus::Oversized);
}

MLF_TEST(backpressure, evidence_loss_is_visible_rather_than_silent) {
  EvidenceStore store(8);
  for (std::uint64_t i = 1; i <= 40; ++i) {
    EvidenceRecord record;
    record.kind = EvidenceKind::HealthCheck;
    record.verdict = EvidenceVerdict::Satisfied;
    record.subject.model = ModelId(1);
    record.subject.version = ModelVersionId(1);
    record.subject.model_generation = ModelGeneration(1);
    record.subject.scope = ScopeId(1);
    record.provenance = Provenance::Synthetic;
    record.generation = EvidenceGeneration(i);
    require_ok(store.publish(record), "publish");
  }
  MLF_CHECK(store.dropped() > 0);
  MLF_CHECK(store.size() <= 8);
}

MLF_TEST(backpressure, a_full_rollout_registry_rejects_rather_than_growing) {
  EngineConfig config;
  config.bounds.max_rollouts = 1;
  mlftest::Scenario scenario = mlftest::make_scenario(241, 2048, config);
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
  require_ok(scenario.engine->create_rollout(plan, rollout, generation), "first");
  const Decision second = scenario.engine->create_rollout(plan, rollout, generation);
  MLF_CHECK(!second.allowed());
  MLF_CHECK(second.has(ReasonCode::BoundsRolloutCount));
  const StoreStats stats = scenario.engine->stats();
  MLF_CHECK_EQ(stats.rollouts, 1u);
}

MLF_TEST(backpressure, a_coordinator_refuses_connections_beyond_its_bound) {
  CoordinatorConfig config;
  config.limits.max_connections = 2;
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  if (!coordinator.start(error, config)) {
    MLF_CHECK_MSG(false, error);
  }
  const std::uint16_t port = coordinator.port();

  LifecycleClient first;
  LifecycleClient second;
  LifecycleClient third;
  MLF_CHECK(first.connect("127.0.0.1", port, error));
  MLF_CHECK(first.hello(WorkerId{}, WorkerBootId{}, CoordinatorEpoch{}, {}, error).ok());
  MLF_CHECK(second.connect("127.0.0.1", port, error));
  MLF_CHECK(second.hello(WorkerId{}, WorkerBootId{}, CoordinatorEpoch{}, {}, error).ok());

  // The third connection is accepted by the OS but closed by the coordinator as
  // soon as it is observed, so its first exchange fails rather than queueing.
  MLF_CHECK(third.connect("127.0.0.1", port, error));
  std::string exchange_error;
  const Reply reply =
      third.hello(WorkerId{}, WorkerBootId{}, CoordinatorEpoch{}, {}, exchange_error);
  MLF_CHECK(!reply.ok());

  first.close();
  second.close();
  third.close();
  coordinator.stop();
}

MLF_TEST(backpressure, the_engine_reports_evidence_gaps_in_its_statistics) {
  EngineConfig config;
  config.bounds.max_evidence = 4;
  mlftest::Scenario scenario = mlftest::make_scenario(242, 1024, config);
  const ModelVersionRecord record = mlftest::version_of(*scenario.engine, scenario.v1);
  for (int i = 0; i < 20; ++i) {
    static_cast<void>(mlftest::publish_evidence(*scenario.engine, record, scenario.global,
                                                EvidenceKind::HealthCheck,
                                                EvidenceVerdict::Satisfied, 1.0));
  }
  const StoreStats stats = scenario.engine->stats();
  MLF_CHECK(stats.evidence_dropped > 0);
  MLF_CHECK(stats.evidence <= 4);
}

MLF_TEST(backpressure, a_second_coordinator_cannot_take_a_listening_port) {
  mlftest::InProcessCoordinator first;
  std::string error;
  MLF_CHECK_MSG(first.start(error), error);
  // Two coordinators must never share one listening port: the second start fails.
  CoordinatorConfig config;
  config.bind_address = "127.0.0.1";
  config.port = first.port();
  LifecycleCoordinator second(config);
  std::string second_error;
  const bool started = second.start(second_error);
  MLF_CHECK(!started);
  if (started) second.stop();
  first.stop();
}

MLF_TEST(backpressure, every_admitted_connection_is_served) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  // Fill the connection limit, then require an answer on every connection,
  // including the last one admitted.
  const std::size_t limit = CoordinatorConfig{}.limits.max_connections;
  std::vector<std::unique_ptr<LifecycleClient>> clients;
  for (std::size_t i = 0; i < limit; ++i) {
    auto client = std::make_unique<LifecycleClient>();
    MLF_CHECK_MSG(client->connect("127.0.0.1", coordinator.port(), error), error);
    clients.push_back(std::move(client));
  }
  std::size_t answered = 0;
  for (auto& client : clients) {
    const Reply hello = client->hello(WorkerId{}, WorkerBootId{}, CoordinatorEpoch{}, {}, error);
    if (hello.ok()) ++answered;
  }
  MLF_CHECK(answered == limit);
  for (auto& client : clients) client->close();
  coordinator.stop();
}

// ---------------------------------------------------------------------------
// The control plane: identity, answers, streams
// ---------------------------------------------------------------------------
namespace {

/// Connect a client and greet the coordinator without claiming a worker.
void join(LifecycleClient& client, std::uint16_t port) {
  std::string error;
  if (!client.connect("127.0.0.1", port, error)) throw mlftest::Failure("connect: " + error);
  const Reply hello = client.hello(WorkerId{}, WorkerBootId{}, CoordinatorEpoch{}, {}, error);
  if (!hello.ok()) throw mlftest::Failure("hello: " + hello.render());
}

/// Register one model with one compatible version directly at the engine.
ModelVersionId seed_version(LifecycleEngine& engine, ModelId& model) {
  require_ok(engine.register_model("wire", "", Provenance::Synthetic, model), "model");
  RegisterVersionRequest request;
  request.model = model;
  request.label = "1";
  request.artifact.set_id = ArtifactSetId(1);
  request.artifact.generation = ArtifactGeneration(1);
  request.artifact.digest = "d";
  request.requirements.backend = "cuda";
  ModelVersionId version;
  require_ok(engine.register_version(request, version), "version");
  EnvironmentProfile environment;
  environment.key = "e";
  require_ok(engine.publish_compatibility(version, environment, CompatibilityOutcome::COMPATIBLE,
                                          "x", Provenance::Synthetic),
             "compatibility");
  return version;
}

HelloMessage lease_of(std::uint64_t worker, std::uint64_t boot) {
  HelloMessage message;
  message.worker = WorkerId(worker);
  message.boot = WorkerBootId(boot);
  return message;
}

/// A connected pair of sockets on the loopback interface.
struct SocketPair {
  Socket near_end{};
  Socket far_end{};
  SocketPair() {
    Socket listener;
    std::string error;
    if (Socket::listen_on("127.0.0.1", 0, 1, listener, error) != ProtocolStatus::Ok ||
        Socket::connect_to("127.0.0.1", listener.local_port(), near_end, error) !=
            ProtocolStatus::Ok ||
        listener.accept(far_end, error) != ProtocolStatus::Ok) {
      throw mlftest::Failure("socket pair: " + error);
    }
  }
};

}  // namespace

MLF_TEST(backpressure, an_answer_with_many_reasons_is_cut_and_sent) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleEngine& engine = coordinator.coordinator().engine();
  ModelId model;
  const ModelVersionId version = seed_version(engine, model);
  for (int i = 0; i < 40; ++i) {
    AttemptRequest attempt;
    attempt.model = model;
    attempt.version = version;
    require_ok(engine.begin_attempt(attempt).decision, "attempt");
  }
  LifecycleClient client;
  join(client, coordinator.port());
  const Reply reply = client.call(ReconcileMessage{}, error);
  MLF_CHECK_EQ(reply.outcome, OutcomeCode::RECONCILIATION_REQUIRED);
  MLF_CHECK_EQ(reply.u64("findings"), 40u);
  MLF_CHECK_EQ(reply.u64("reasons_total"), 40u);
  MLF_CHECK_EQ(reply.reasons.size(), client.limits().max_reasons);
  client.close();
  coordinator.stop();
}

MLF_TEST(backpressure, a_peer_that_never_reads_does_not_stop_the_others) {
  mlftest::InProcessCoordinator coordinator;
  CoordinatorConfig config;
  config.send_timeout_millis = 100;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error, config), error);
  Socket silent;
  MLF_CHECK(Socket::connect_to("127.0.0.1", coordinator.port(), silent, error) ==
            ProtocolStatus::Ok);
  // Ask without end and never read an answer. The coordinator ends the session; until
  // then this thread is held up by its own full send buffer.
  std::thread flood([&silent]() {
    std::vector<std::uint8_t> payload;
    static_cast<void>(encode(QueryStateMessage{}, ProtocolLimits{}, payload));
    std::vector<std::uint8_t> frame;
    static_cast<void>(
        encode_frame(make_frame(MessageType::QUERY_STATE, payload), ProtocolLimits{}, frame));
    std::string send_error;
    while (silent.send_all(frame.data(), frame.size(), send_error) == ProtocolStatus::Ok) {
    }
  });
  flood.join();
  LifecycleClient client;
  join(client, coordinator.port());
  client.close();
  coordinator.stop();
}

MLF_TEST(backpressure, a_long_pipelined_stream_is_not_oversized) {
  ProtocolLimits limits;
  limits.max_payload_bytes = 256;
  Frame frame;
  frame.type = MessageType::REGISTER_MODEL;
  frame.payload.assign(200, 7);
  std::vector<std::uint8_t> encoded;
  MLF_CHECK(encode_frame(frame, limits, encoded) == ProtocolStatus::Ok);
  std::vector<std::uint8_t> stream;
  for (int i = 0; i < 20; ++i) stream.insert(stream.end(), encoded.begin(), encoded.end());
  // Every piece ends inside a frame, so the decoder always holds a partial one.
  FrameDecoder decoder(limits);
  std::size_t frames = 0;
  for (std::size_t at = 0; at < stream.size(); at += 150) {
    const std::size_t size = std::min<std::size_t>(150, stream.size() - at);
    MLF_CHECK_EQ(decoder.feed(stream.data() + at, size), ProtocolStatus::Ok);
    Frame out;
    while (decoder.next(out) == ProtocolStatus::Ok) ++frames;
  }
  MLF_CHECK_EQ(frames, 20u);
}

MLF_TEST(backpressure, a_channel_receives_under_its_own_limits) {
  SocketPair pair;
  std::string error;
  ProtocolLimits narrow;
  narrow.max_payload_bytes = 64;
  Frame frame;
  frame.type = MessageType::REGISTER_MODEL;
  frame.payload.assign(1000, 1);
  FrameChannel wide(std::move(pair.near_end));
  FrameChannel receiver(std::move(pair.far_end), narrow);
  MLF_CHECK(wide.send(frame, error) == ProtocolStatus::Ok);
  Frame out;
  MLF_CHECK_EQ(receiver.receive(out, error), ProtocolStatus::Oversized);
}

MLF_TEST(backpressure, a_late_answer_is_not_taken_for_the_next_one) {
  Socket listener;
  std::string error;
  MLF_CHECK(Socket::listen_on("127.0.0.1", 0, 1, listener, error) == ProtocolStatus::Ok);
  LifecycleClient client;
  MLF_CHECK(client.connect("127.0.0.1", listener.local_port(), error));
  Socket accepted;
  MLF_CHECK(listener.accept(accepted, error) == ProtocolStatus::Ok);
  FrameChannel server(std::move(accepted));
  // A frame that is no answer comes first, the answer to the first request after it.
  Reply answer;
  answer.outcome = OutcomeCode::Accepted;
  answer.set("answers", std::string("the first request"));
  std::vector<std::uint8_t> payload;
  MLF_CHECK(encode(answer, ProtocolLimits{}, payload) == ProtocolStatus::Ok);
  MLF_CHECK(server.send(make_frame(MessageType::COMMAND, {}), error) == ProtocolStatus::Ok);
  MLF_CHECK(server.send(make_frame(MessageType::REPLY, payload), error) == ProtocolStatus::Ok);
  const Reply first = client.call(QueryStateMessage{}, error);
  MLF_CHECK_EQ(first.outcome, OutcomeCode::OUTCOME_UNKNOWN);
  const Reply second = client.call(QueryStateMessage{}, error);
  MLF_CHECK(!second.ok());
  MLF_CHECK(second.find("answers") == nullptr);
}

MLF_TEST(backpressure, a_greeting_does_not_speak_for_a_worker) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleClient worker;
  join(worker, coordinator.port());
  MLF_CHECK(worker.call_as(MessageType::REGISTER_WORKER, lease_of(3, 30), error).ok());
  LifecycleClient stranger;
  MLF_CHECK(stranger.connect("127.0.0.1", coordinator.port(), error));
  MLF_CHECK(stranger.hello(WorkerId(3), WorkerBootId(30), CoordinatorEpoch{}, {}, error).ok());
  stranger.close();
  // By the time later requests are answered the closed connection has been handled.
  LifecycleClient probe;
  join(probe, coordinator.port());
  for (int i = 0; i < 5; ++i) MLF_CHECK(probe.call(QueryStateMessage{}, error).ok());
  MLF_CHECK(coordinator.coordinator().engine().worker_boot_current(WorkerId(3), WorkerBootId(30)));
  worker.close();
  probe.close();
  coordinator.stop();
}

MLF_TEST(backpressure, one_lease_lives_on_one_connection) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleClient worker;
  join(worker, coordinator.port());
  MLF_CHECK(worker.call_as(MessageType::REGISTER_WORKER, lease_of(3, 30), error).ok());
  LifecycleClient second;
  join(second, coordinator.port());
  MLF_CHECK(!second.call_as(MessageType::REGISTER_WORKER, lease_of(3, 30), error).ok());
  // Nor does one connection collect leases it could not give back.
  MLF_CHECK(!worker.call_as(MessageType::REGISTER_WORKER, lease_of(4, 40), error).ok());
  MLF_CHECK(!coordinator.coordinator().engine().worker(WorkerId(4)).has_value());
  worker.close();
  second.close();
  coordinator.stop();
}

MLF_TEST(backpressure, stage_evidence_sent_over_the_wire_counts_for_its_stage) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleEngine& engine = coordinator.coordinator().engine();
  ModelId model;
  const ModelVersionId version = seed_version(engine, model);
  LifecycleClient client;
  join(client, coordinator.port());
  PromotionMessage promotion;
  promotion.request.model = model;
  promotion.request.candidate = version;
  promotion.request.scope = ScopeId(1);
  promotion.request.environment_key = "e";
  MLF_CHECK(client.call(promotion, error).ok());
  RolloutPlanMessage plan;
  plan.request.model = model;
  plan.request.candidate = version;
  plan.request.root_scope = ScopeId(1);
  CohortSpec cohort;
  cohort.name = "c";
  cohort.scopes = {ScopeId(1)};
  plan.request.cohorts.push_back(cohort);
  StageSpec stage;
  stage.name = "s";
  stage.cohort_indices = {0};
  Criterion health;
  health.kind = EvidenceKind::HealthCheck;
  health.threshold = 0.9;
  stage.acceptance.push_back(health);
  plan.request.stages.push_back(stage);
  const Reply planned = client.call(plan, error);
  MLF_CHECK_MSG(planned.ok(), planned.render());
  ProgressMessage progress;
  progress.request.rollout = RolloutId(planned.u64("rollout_id"));
  MLF_CHECK(client.call_as(MessageType::BEGIN_ROLLOUT, progress, error).ok());
  PublishEvidenceMessage evidence;
  evidence.version = version;
  evidence.scope = ScopeId(1);
  evidence.rollout = progress.request.rollout;
  evidence.stage = engine.rollout(progress.request.rollout)->stages[0].id;
  evidence.kind = EvidenceKind::HealthCheck;
  evidence.verdict = EvidenceVerdict::Satisfied;
  evidence.value = 0.99;
  evidence.provenance = Provenance::Synthetic;
  MLF_CHECK(client.call(evidence, error).ok());
  const Reply advanced = client.call_as(MessageType::ADVANCE_STAGE, progress, error);
  MLF_CHECK_MSG(advanced.ok(), advanced.render());
  client.close();
  coordinator.stop();
}

MLF_TEST(backpressure, a_health_reading_does_not_become_residency) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleEngine& engine = coordinator.coordinator().engine();
  ModelId model;
  PublishEvidenceMessage evidence;
  evidence.version = seed_version(engine, model);
  evidence.scope = ScopeId(1);
  evidence.kind = EvidenceKind::HealthCheck;
  evidence.verdict = EvidenceVerdict::Satisfied;
  evidence.provenance = Provenance::Synthetic;
  LifecycleClient client;
  join(client, coordinator.port());
  MLF_CHECK(client.call_as(MessageType::PUBLISH_HEALTH, evidence, error).ok());
  const std::vector<EvidenceRecord> stored = engine.all_evidence();
  MLF_CHECK_EQ(stored.size(), 1u);
  MLF_CHECK_EQ(stored.front().kind, EvidenceKind::HealthCheck);
  client.close();
  coordinator.stop();
}

MLF_TEST(backpressure, reconciliation_goes_by_the_newest_word_of_a_publisher) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleEngine& engine = coordinator.coordinator().engine();
  ModelId model;
  const ModelVersionId version = seed_version(engine, model);
  LifecycleClient client;
  join(client, coordinator.port());
  PromotionMessage promotion;
  promotion.request.model = model;
  promotion.request.candidate = version;
  promotion.request.scope = ScopeId(1);
  promotion.request.environment_key = "e";
  promotion.request.request_immediate_cutover = true;
  MLF_CHECK(client.call(promotion, error).ok());
  PublishEvidenceMessage residency;
  residency.version = version;
  residency.scope = ScopeId(1);
  residency.kind = EvidenceKind::ResidencyReady;
  residency.verdict = EvidenceVerdict::Satisfied;
  residency.provenance = Provenance::Synthetic;
  MLF_CHECK(client.call(residency, error).ok());
  MLF_CHECK_EQ(client.call(ReconcileMessage{}, error).outcome, OutcomeCode::Ok);
  residency.verdict = EvidenceVerdict::Unsatisfied;
  MLF_CHECK(client.call(residency, error).ok());
  MLF_CHECK_EQ(client.call(ReconcileMessage{}, error).outcome,
               OutcomeCode::RECONCILIATION_REQUIRED);
  client.close();
  coordinator.stop();
}

MLF_TEST(backpressure, a_worker_keeps_the_commands_that_cross_its_reports) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleEngine& engine = coordinator.coordinator().engine();
  ModelId model;
  const ModelVersionId version = seed_version(engine, model);
  WorkerConfig config;
  config.coordinator_port = coordinator.port();
  config.worker_id = WorkerId(8);
  LifecycleWorker worker(config);
  MLF_CHECK_MSG(worker.start(error), error);
  LifecycleClient client;
  join(client, coordinator.port());
  std::vector<AttemptId> attempts;
  for (int i = 0; i < 3; ++i) {
    AttemptRequestMessage request;
    request.worker = WorkerId(8);
    request.model = model;
    request.version = version;
    request.scope = ScopeId(1);
    const Reply reply = client.call_as(MessageType::REQUEST_WARM, request, error);
    MLF_CHECK_MSG(reply.ok(), reply.render());
    attempts.push_back(AttemptId(reply.u64("attempt_id")));
  }
  // Answered requests of a later iteration: all three commands are on their way.
  for (int i = 0; i < 3; ++i) MLF_CHECK(client.call(QueryStateMessage{}, error).ok());
  for (std::size_t i = 0; i < attempts.size(); ++i) {
    std::string serve_error;
    MLF_CHECK_MSG(worker.serve_one(serve_error), serve_error);
  }
  for (const AttemptId attempt : attempts) {
    MLF_CHECK_EQ(engine.attempt(attempt)->state, AttemptState::Completed);
  }
  worker.stop();
  client.close();
  coordinator.stop();
}

MLF_TEST(backpressure, an_unknown_version_is_reported_as_unknown) {
  mlftest::InProcessCoordinator coordinator;
  std::string error;
  MLF_CHECK_MSG(coordinator.start(error), error);
  LifecycleClient client;
  join(client, coordinator.port());
  QueryStateMessage query;
  query.version = ModelVersionId(77);
  MLF_CHECK_EQ(client.call(query, error).outcome, OutcomeCode::NOT_FOUND);
  client.close();
  coordinator.stop();
}
