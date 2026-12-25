// Elephant Flow Governor - promises of the governor that were once broken.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "efg/efg.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

using namespace efg;
using namespace efgtest;

namespace {

constexpr Generation kFirst = Generation::initial();

/// A contiguous evidence stream of one flow with every property a case varies.
struct Stream {
    Governor& governor;
    FlowId flow;
    Tick cursor{kStart};
    Generation generation{Generation::initial()};
    u64 publisher{1};
    u64 publisher_boot{1};
    ProtectionState protection{ProtectionState::Unprotected};
    u64 validity{100000};
    u64 fixed_window{0};
    Generation path_generation{Generation::initial()};
    PathId path{1};
    u64 cumulative{0};
    u64 sequence{0};

    FlowSample next(u64 bytes_per_tick, u64 ticks = 10) {
        ++sequence;
        cumulative += bytes_per_tick * ticks;
        FlowSample value =
            sample(flow, EvidenceWindowId{fixed_window == 0 ? sequence : fixed_window}, cursor,
                   cursor + ticks, cumulative, bytes_per_tick * ticks, path, path_generation,
                   sequence, generation, validity);
        value.protection = protection;
        value.provenance = provenance(publisher, publisher_boot, 1, sequence, cursor);
        value.provenance.digest = value.digest();
        cursor += ticks;
        return value;
    }

    StatusOr<FlowDecision> send(u64 bytes_per_tick) {
        return governor.submit_evidence(next(bytes_per_tick));
    }

    ElephantState push(u64 bytes_per_tick) {
        const StatusOr<FlowDecision> decision = send(bytes_per_tick);
        EFG_CHECK_OK(decision);
        return decision.value().classification.state;
    }

    ElephantState qualify(u64 bytes_per_tick = 3000, int windows = 4) {
        ElephantState state = ElephantState::Unknown;
        for (int i = 0; i < windows; ++i) {
            state = push(bytes_per_tick);
        }
        return state;
    }

    [[nodiscard]] FlowClassification look(Tick now) const {
        const StatusOr<FlowClassification> found = governor.classification(flow, generation, now);
        EFG_CHECK_OK(found);
        return found.value();
    }
};

Stream stream(Governor& governor, u64 flow, Tick begin = kStart) {
    return Stream{governor, FlowId{flow}, begin};
}

std::vector<std::byte> stored(const Governor& governor) {
    ByteWriter writer(1u << 24);
    EFG_CHECK_STATUS_OK(governor.serialize(writer));
    return writer.buffer();
}

Status restore(Governor& governor, std::span<const std::byte> bytes, Tick now) {
    governor.set_incarnation(boot(2, 2));
    ByteReader reader(bytes);
    return governor.deserialize(reader, now);
}

template <typename G>
u64 fence(G& governor, PublisherId publisher, BootId publisher_boot, Tick now) {
    u64 fenced = 0;
    if constexpr (requires { governor.fence_publisher(publisher, publisher_boot, now, fenced); }) {
        EFG_CHECK_STATUS_OK(governor.fence_publisher(publisher, publisher_boot, now, fenced));
    }
    return fenced;
}

template <typename G>
void revalidate(G& governor, Tick now) {
    if constexpr (requires { governor.revalidate_after_replay(now); }) {
        EFG_CHECK_STATUS_OK(governor.revalidate_after_replay(now));
    }
}

std::size_t live_at(const Governor& governor, IntentKind kind, Tick now) {
    std::size_t count = 0;
    for (const GovernanceIntent& intent : governor.intents().all_intents()) {
        count += intent.kind == kind && intent.live_at(now) ? 1u : 0u;
    }
    return count;
}

PolicyDocument single_rule(ThresholdKind kind, u64 value) {
    PolicyDocument policy = default_policy();
    policy.enter_rule = RuleSet{};
    policy.enter_rule.nodes.push_back(
        RuleNode{RuleKind::Threshold, Threshold{kind, value, ServiceClass::Unknown}, {}});
    policy.enter_rule.root = 0;
    EFG_CHECK_STATUS_OK(policy.finalize());
    return policy;
}

PolicyDocument short_intents(u64 ticks) {
    PolicyDocument policy = default_policy();
    policy.authorization.max_intent_duration_ticks = ticks;
    EFG_CHECK_STATUS_OK(policy.finalize());
    return policy;
}

void install_with(Governor& governor, const PolicyDocument& policy) {
    governor.set_incarnation(boot());
    EFG_CHECK_STATUS_OK(governor.submit_policy(policy));
    EFG_CHECK_STATUS_OK(governor.submit_capacity(capacity(ResourceId{1}, 10000000, 1000000)));
    EFG_CHECK_STATUS_OK(governor.submit_path(path(PathId{1}, {ResourceId{1}})));
}

void install(Governor& governor) { install_with(governor, default_policy()); }

}  // namespace

// --- Evidence -----------------------------------------------------------------

EFG_TEST(contract_governor, a_refused_first_window_replaces_nothing) {
    GovernorConfig config;
    config.max_bytes_per_window = 50000;
    Governor governor(config);
    install(governor);
    Stream first = stream(governor, 1);
    EFG_CHECK_EQ(first.qualify(), ElephantState::Elephant);
    const std::size_t live = governor.intents().live_count();

    Stream second = stream(governor, 1, first.cursor);
    second.generation = Generation{2};
    EFG_CHECK_EQ(second.send(9000).code(), StatusCode::Oversized);
    EFG_CHECK_EQ(governor.flow_count(), 1u);
    EFG_CHECK_EQ(governor.counters().flow_generation_rollovers, 0u);
    EFG_CHECK_EQ(governor.intents().live_count(), live);
    EFG_CHECK_EQ(first.push(3000), ElephantState::Elephant);
}

EFG_TEST(contract_governor, evidence_that_leaves_no_room_for_a_decision_is_not_kept) {
    Governor governor;
    install(governor);
    FlowSample value = stream(governor, 1).next(3000);
    value.validity = ValidityWindow{UINT64_MAX - 5, UINT64_MAX};
    value.provenance.digest = value.digest();
    EFG_CHECK(!governor.submit_evidence(value).ok());
    EFG_CHECK_EQ(governor.flow_count(), 0u);
    EFG_CHECK_EQ(governor.counters().evidence_accepted, 0u);
    EFG_CHECK_EQ(governor.counters().evidence_rejected, 1u);
}

EFG_TEST(contract_governor, a_window_that_arrives_after_a_later_sweep_is_decided) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    EFG_CHECK_OK(governor.tick(flow.cursor + 15));
    const StatusOr<FlowDecision> late = flow.send(3000);
    EFG_CHECK_OK(late);
    EFG_CHECK_EQ(late.value().classification.state, ElephantState::Elephant);
    EFG_CHECK_EQ(governor.counters().evidence_accepted, 5u);
}

EFG_TEST(contract_governor, a_reused_window_identifier_still_confirms) {
    Governor governor;
    install_with(governor, hysteresis_policy(2, 3));
    Stream flow = stream(governor, 1);
    flow.fixed_window = 7;
    EFG_CHECK_EQ(flow.qualify(6000, 5), ElephantState::Elephant);
}

EFG_TEST(contract_governor, a_malformed_policy_is_counted_as_rejected) {
    Governor governor;
    install(governor);
    PolicyDocument malformed = default_policy();
    malformed.validity = ValidityWindow{5, 5};
    EFG_CHECK(!governor.submit_policy(malformed).ok());
    EFG_CHECK_EQ(governor.counters().policy_rejected, 1u);
}

EFG_TEST(contract_governor, a_window_refused_for_want_of_room_is_counted_as_rejected) {
    GovernorConfig config;
    config.max_flows = 1;
    Governor governor(config);
    install(governor);
    (void)stream(governor, 1).push(3000);
    EFG_CHECK_EQ(stream(governor, 2).send(3000).code(), StatusCode::CapacityExceeded);
    EFG_CHECK_EQ(governor.counters().evidence_rejected, 1u);
}

EFG_TEST(contract_governor, a_flow_qualifies_again_after_a_telemetry_gap) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    flow.cursor += 500;
    EFG_CHECK_EQ(flow.push(3000), ElephantState::Suspended);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    EFG_CHECK_EQ(governor.counters().evidence_gaps, 1u);
}

// --- Classification -----------------------------------------------------------

EFG_TEST(contract_governor, a_classification_ends_with_its_configured_lifetime) {
    GovernorConfig config;
    config.classification_validity_ticks = 100;
    Governor governor(config);
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    const Tick decided = flow.cursor;
    // Looking at the same evidence again does not extend the decision.
    const FlowClassification last = flow.look(decided + 99);
    EFG_CHECK_EQ(last.state, ElephantState::Elephant);
    const StatusOr<DecisionBatch> batch = governor.tick(decided + 100);
    EFG_CHECK_OK(batch);
    EFG_CHECK_EQ(batch.value().suspensions, 1u);
    EFG_CHECK_EQ(governor.counters().classifications_expired, 1u);
    EFG_CHECK_EQ(governor.intents().live_count(), 0u);
    EFG_CHECK_EQ(flow.look(decided + 100).state, ElephantState::Suspended);
    EFG_CHECK_EQ(last.validity.expires_at, decided + 100);
}

EFG_TEST(contract_governor, a_moved_path_generation_withdraws_authority) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(9000), ElephantState::Elephant);
    EFG_CHECK(governor.intents().live_count() > 0);
    EFG_CHECK_STATUS_OK(governor.submit_path(
        path(PathId{1}, {ResourceId{1}}, flow.cursor, 100000, Generation{2})));
    const FlowClassification moved = flow.look(flow.cursor);
    EFG_CHECK_EQ(moved.state, ElephantState::Suspended);
    EFG_CHECK_EQ(governor.intents().live_count(), 0u);
    EFG_CHECK(has_reason(moved.reasons, ReasonCode::PathGenerationChanged));
    // Evidence that still names the older generation does not earn it back.
    EFG_CHECK_EQ(flow.qualify(9000), ElephantState::Suspended);
}

EFG_TEST(contract_governor, a_moved_capacity_generation_fences_intents_at_once) {
    Governor governor;
    install(governor);
    EFG_CHECK_EQ(stream(governor, 1).qualify(9000), ElephantState::Elephant);
    const std::size_t live = governor.intents().live_count();
    EFG_CHECK(live > 0);
    EFG_CHECK_STATUS_OK(governor.submit_capacity(
        capacity(ResourceId{1}, 20000000, 1000000, kStart, 100000, Generation{2}, 2)));
    EFG_CHECK_EQ(governor.intents().live_count(), 0u);
    EFG_CHECK_EQ(governor.counters().intents_fenced, static_cast<u64>(live));
}

EFG_TEST(contract_governor, a_new_incarnation_fences_the_intents_of_the_old_one) {
    Governor governor;
    install(governor);
    EFG_CHECK_EQ(stream(governor, 1).qualify(9000), ElephantState::Elephant);
    EFG_CHECK(governor.intents().live_count() > 0);
    governor.set_incarnation(boot(2, 2));
    EFG_CHECK_EQ(governor.intents().live_count(), 0u);
}

EFG_TEST(contract_governor, an_expired_binding_snapshot_is_not_covered_by_another_resource) {
    Governor governor;
    governor.set_incarnation(boot());
    EFG_CHECK_STATUS_OK(governor.submit_policy(default_policy()));
    EFG_CHECK_STATUS_OK(
        governor.submit_capacity(capacity(ResourceId{1}, 10000000, 1000000, kStart, 60)));
    EFG_CHECK_STATUS_OK(governor.submit_capacity(capacity(ResourceId{2}, 90000000, 0)));
    EFG_CHECK_STATUS_OK(governor.submit_path(path(PathId{1}, {ResourceId{1}, ResourceId{2}})));
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    EFG_CHECK_EQ(flow.look(kStart + 59).state, ElephantState::Elephant);
    EFG_CHECK_EQ(flow.look(kStart + 60).state, ElephantState::Suspended);
}

EFG_TEST(contract_governor, a_rollover_voids_the_older_classification) {
    Governor governor;
    install(governor);
    Stream first = stream(governor, 1);
    EFG_CHECK_EQ(first.qualify(), ElephantState::Elephant);
    Stream second = stream(governor, 1, first.cursor);
    second.generation = Generation{2};
    (void)second.push(3000);
    EFG_CHECK_EQ(first.look(first.cursor).state, ElephantState::Suspended);
    EFG_CHECK_EQ(first.send(3000).code(), StatusCode::Stale);
    // The older generation is not a competitor of the newer one either.
    const StatusOr<FlowDecision> next = second.send(3000);
    EFG_CHECK_OK(next);
    EFG_CHECK_EQ(next.value().classification.measurements.competing_flows, 0u);
}

EFG_TEST(contract_governor, replaced_generations_do_not_fill_the_population) {
    GovernorConfig config;
    config.max_flows = 1;
    Governor governor(config);
    install(governor);
    for (u64 generation = 1; generation <= 5; ++generation) {
        Stream flow = stream(governor, 1, kStart + generation * 100);
        flow.generation = Generation{generation};
        EFG_CHECK_OK(flow.send(3000));
    }
    EFG_CHECK_EQ(governor.flow_count(), 1u);
    Stream old = stream(governor, 1, kStart + 900);
    old.generation = Generation{4};
    EFG_CHECK_EQ(old.send(3000).code(), StatusCode::Stale);
}

EFG_TEST(contract_governor, a_flow_that_left_needs_every_confirmation_again) {
    GovernorConfig config;
    config.samples_per_flow = 2;
    Governor governor(config);
    install_with(governor, hysteresis_policy(3, 1));
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(6000), ElephantState::Elephant);
    (void)flow.push(100);
    EFG_CHECK_EQ(flow.push(100), ElephantState::NotElephant);
    EFG_CHECK_EQ(flow.push(9000), ElephantState::NotElephant);
    EFG_CHECK_EQ(flow.push(9000), ElephantState::NotElephant);
    EFG_CHECK_EQ(flow.push(9000), ElephantState::Elephant);
}

EFG_TEST(contract_governor, confirmations_are_not_inherited_from_another_publisher_incarnation) {
    Governor governor;
    install_with(governor, hysteresis_policy(3, 3));
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(6000, 3), ElephantState::NotElephant);
    flow.publisher_boot = 2;
    EFG_CHECK_EQ(flow.push(6000), ElephantState::NotElephant);
    EFG_CHECK_EQ(flow.push(6000), ElephantState::NotElephant);
    EFG_CHECK_EQ(flow.push(6000), ElephantState::Elephant);
}

EFG_TEST(contract_governor, a_policy_issued_ahead_does_not_refuse_the_evidence_before_it) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    PolicyDocument ahead = default_policy(kStart + 200);
    ahead.generation = Generation{2};
    EFG_CHECK_STATUS_OK(ahead.finalize());
    EFG_CHECK_STATUS_OK(governor.submit_policy(ahead));
    EFG_CHECK_EQ(flow.push(3000), ElephantState::Suspended);
}

EFG_TEST(contract_governor, a_policy_changed_after_it_was_finalized_is_refused) {
    Governor governor;
    governor.set_incarnation(boot());
    PolicyDocument policy = default_policy();
    policy.authorization.max_shaping_reduction_bp = 10000;
    EFG_CHECK_EQ(governor.submit_policy(policy).code(), StatusCode::IntegrityFailure);
    EFG_CHECK(governor.policy() == nullptr);
    EFG_CHECK_EQ(governor.counters().policy_rejected, 1u);
}

EFG_TEST(contract_governor, volume_above_the_guarantee_can_qualify_a_flow) {
    Governor governor;
    install_with(governor, single_rule(ThresholdKind::ExcessOverGuarantee, 40000));
    Stream flow = stream(governor, 1);
    // 1000 of the 3000 bytes in every tick are covered by the reserved band.
    EFG_CHECK_EQ(flow.push(3000), ElephantState::NotElephant);
    EFG_CHECK_EQ(flow.push(3000), ElephantState::Elephant);
    EFG_CHECK_EQ(flow.look(flow.cursor).measurements.excess_over_guarantee, 40000u);
}

EFG_TEST(contract_governor, the_trace_keeps_to_its_configured_bound) {
    GovernorConfig config;
    config.max_trace_entries = 2;
    Governor governor(config);
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    const FlowClassification bounded = flow.look(flow.cursor);
    EFG_CHECK_EQ(bounded.trace.size(), 2u);
    EFG_CHECK(bounded.trace_truncated);
    EFG_CHECK(has_reason(bounded.reasons, ReasonCode::ResourceShareThresholdMet));
}

// --- Competitors and completion -----------------------------------------------

EFG_TEST(contract_governor, the_first_decision_already_sees_the_competitors) {
    Governor governor;
    install(governor);
    EFG_CHECK_EQ(stream(governor, 1).qualify(), ElephantState::Elephant);
    const StatusOr<FlowDecision> first = stream(governor, 2).send(3000);
    EFG_CHECK_OK(first);
    EFG_CHECK_EQ(first.value().classification.measurements.competing_flows, 1u);
    EFG_CHECK_EQ(first.value().classification.measurements.competing_elephants, 1u);
}

EFG_TEST(contract_governor, a_flow_that_ended_does_not_compete) {
    GovernorConfig config;
    config.max_flows = 2;
    Governor governor(config);
    install(governor);
    Stream ended = stream(governor, 1);
    (void)ended.qualify();
    Stream flow = stream(governor, 2);
    (void)flow.qualify();
    EFG_CHECK_STATUS_OK(governor.complete_flow(FlowId{1}, kFirst, ended.cursor));
    EFG_CHECK_EQ(flow.look(flow.cursor).measurements.competing_flows, 0u);
    // The third flow takes the place of the completed one.
    (void)stream(governor, 3).push(3000);
    EFG_CHECK_EQ(governor.counters().flow_evictions, 1u);
    EFG_CHECK_EQ(flow.look(flow.cursor).measurements.competing_flows, 1u);
}

EFG_TEST(contract_governor, a_completion_reported_after_a_later_sweep_counts_once) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    EFG_CHECK_OK(governor.tick(flow.cursor + 20));
    EFG_CHECK_STATUS_OK(governor.complete_flow(FlowId{1}, kFirst, flow.cursor));
    EFG_CHECK_STATUS_OK(governor.complete_flow(FlowId{1}, kFirst, flow.cursor));
    EFG_CHECK_EQ(governor.counters().flow_completions, 1u);
    EFG_CHECK_EQ(flow.look(flow.cursor + 20).state, ElephantState::NotElephant);
}

EFG_TEST(contract_governor, a_withdrawal_is_counted_once) {
    Governor governor;
    governor.set_incarnation(boot());
    EFG_CHECK_STATUS_OK(governor.submit_policy(default_policy()));
    EFG_CHECK_STATUS_OK(
        governor.submit_capacity(capacity(ResourceId{1}, 10000000, 1000000, kStart, 100)));
    EFG_CHECK_STATUS_OK(governor.submit_path(path(PathId{1}, {ResourceId{1}})));
    Stream flow = stream(governor, 1);
    flow.validity = 200;
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    EFG_CHECK_OK(governor.tick(kStart + 100));
    EFG_CHECK_OK(governor.tick(kStart + 300));
    EFG_CHECK_EQ(governor.counters().authority_revocations, 1u);
}

// --- Intents ------------------------------------------------------------------

EFG_TEST(contract_governor, a_standing_suppression_is_recorded_once) {
    Governor governor;
    PolicyDocument policy = default_policy();
    policy.authorization.min_impact_severity = 10000;
    EFG_CHECK_STATUS_OK(policy.finalize());
    install_with(governor, policy);
    EFG_CHECK_EQ(stream(governor, 1).qualify(3000, 18), ElephantState::Elephant);
    EFG_CHECK_EQ(governor.intents().size(), 1u);
}

EFG_TEST(contract_governor, a_flow_with_a_long_record_gets_no_intent_twice) {
    Governor governor;
    install_with(governor, short_intents(20));
    Stream flow = stream(governor, 1);
    for (int window = 0; window < 60; ++window) {
        (void)flow.push(9000);
        EFG_CHECK_OK(governor.tick(flow.cursor));
        EFG_CHECK(live_at(governor, IntentKind::EscalateCongestion, flow.cursor) <= 1u);
    }
}

EFG_TEST(contract_governor, a_flow_without_sweeps_still_gets_its_next_intent) {
    Governor governor;
    install_with(governor, short_intents(20));
    Stream flow = stream(governor, 1);
    for (int window = 0; window < 60; ++window) {
        (void)flow.push(9000);
    }
    EFG_CHECK_EQ(live_at(governor, IntentKind::EscalateCongestion, flow.cursor), 1u);
}

EFG_TEST(contract_governor, an_explanation_says_that_its_intent_list_was_cut) {
    Governor governor;
    install_with(governor, short_intents(10));
    Stream flow = stream(governor, 1);
    (void)flow.qualify(9000, 40);
    // The explanation lists a bounded number of them and says so.
    const StatusOr<Explanation> explanation = governor.explain(FlowId{1}, kFirst, flow.cursor);
    EFG_CHECK_OK(explanation);
    EFG_CHECK_EQ(explanation.value().intents.size(), limits::kMaxIntentListPerFlow);
    EFG_CHECK(explanation.value().truncated);
}

EFG_TEST(contract_governor, a_protected_competitor_is_never_a_target) {
    Governor governor;
    install(governor);
    Stream guarded = stream(governor, 1);
    guarded.protection = ProtectionState::Protected;
    EFG_CHECK_EQ(guarded.qualify(), ElephantState::Elephant);
    EFG_CHECK_EQ(stream(governor, 2).qualify(), ElephantState::Elephant);
    EFG_CHECK_EQ(live_at(governor, IntentKind::ReduceCompetingAdmission, kStart + 40), 0u);
    EFG_CHECK_EQ(stream(governor, 3).qualify(), ElephantState::Elephant);
    std::size_t reductions = 0;
    for (const GovernanceIntent& intent : governor.intents().live_intents()) {
        if (intent.kind == IntentKind::ReduceCompetingAdmission) {
            EFG_CHECK_EQ(intent.requested.targets, 1u);
            ++reductions;
        }
    }
    EFG_CHECK(reductions > 0);
}

EFG_TEST(contract_governor, a_sweep_does_not_act_on_a_competitor_it_withdraws) {
    Governor governor;
    install_with(governor, short_intents(10));
    EFG_CHECK_EQ(stream(governor, 1).qualify(), ElephantState::Elephant);
    Stream silent = stream(governor, 2);
    silent.validity = 100;
    EFG_CHECK_EQ(silent.qualify(), ElephantState::Elephant);
    const Tick sweep = kStart + 200;
    const StatusOr<DecisionBatch> batch = governor.tick(sweep);
    EFG_CHECK_OK(batch);
    EFG_CHECK_EQ(batch.value().suspensions, 1u);
    EFG_CHECK_EQ(live_at(governor, IntentKind::ReduceCompetingAdmission, sweep), 0u);
}

EFG_TEST(contract_governor, a_replaced_publisher_incarnation_loses_its_authority_at_once) {
    Governor governor;
    install(governor);
    Stream first = stream(governor, 1);
    Stream second = stream(governor, 2);
    Stream other = stream(governor, 3);
    other.publisher = 2;
    EFG_CHECK_EQ(first.qualify(), ElephantState::Elephant);
    EFG_CHECK_EQ(second.qualify(), ElephantState::Elephant);
    EFG_CHECK_EQ(other.qualify(), ElephantState::Elephant);
    const Tick now = first.cursor;
    const std::size_t untouched = governor.intents().live_count();

    const u64 fenced = fence(governor, PublisherId{1}, BootId{1}, now);
    EFG_CHECK(fenced > 0);
    EFG_CHECK_EQ(governor.counters().intents_fenced, fenced);
    EFG_CHECK_EQ(governor.intents().live_count() + fenced, untouched);
    for (const GovernanceIntent& intent : governor.intents().live_intents()) {
        EFG_CHECK_EQ(intent.flow.value(), 3u);
    }
    EFG_CHECK_EQ(first.look(now).state, ElephantState::Suspended);
    EFG_CHECK_EQ(second.look(now).state, ElephantState::Suspended);
    EFG_CHECK_EQ(other.look(now).state, ElephantState::Elephant);

    // Without a publisher the boot alone names the incarnation.
    (void)fence(governor, PublisherId{}, BootId{1}, now);
    EFG_CHECK_EQ(other.look(now).state, ElephantState::Suspended);
    EFG_CHECK_EQ(governor.intents().live_count(), 0u);
    first.publisher_boot = 2;
    EFG_CHECK_EQ(first.push(3000), ElephantState::Elephant);
}

// --- Durable state --------------------------------------------------------------

EFG_TEST(contract_governor, a_flow_with_a_folded_history_can_be_restored) {
    GovernorConfig config;
    config.max_history_per_flow = 4;
    Governor governor(config);
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(3000, 12), ElephantState::Elephant);
    const ClassificationHistory* before = governor.history(FlowId{1}, kFirst);
    EFG_REQUIRE(before != nullptr);
    EFG_CHECK(before->folded_count() > 0);

    Governor restored(config);
    EFG_CHECK_STATUS_OK(restore(restored, stored(governor), flow.cursor));
    const ClassificationHistory* after = restored.history(FlowId{1}, kFirst);
    EFG_REQUIRE(after != nullptr);
    // One transition more: the demotion.
    EFG_CHECK_EQ(after->folded_count(), before->folded_count() + 1);
}

EFG_TEST(contract_governor, evidence_after_a_completion_does_not_lose_the_store) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    (void)flow.qualify();
    EFG_CHECK_STATUS_OK(governor.complete_flow(FlowId{1}, kFirst, flow.cursor));
    EFG_CHECK_EQ(flow.push(3000), ElephantState::NotElephant);
    Governor restored;
    EFG_CHECK_STATUS_OK(restore(restored, stored(governor), flow.cursor));
    const FlowLedger* ledger = restored.ledger(FlowId{1}, kFirst);
    EFG_REQUIRE(ledger != nullptr);
    EFG_CHECK(ledger->completed());
}

EFG_TEST(contract_governor, a_recovery_tick_before_the_stored_one_loses_nothing) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    Governor restored;
    EFG_CHECK_STATUS_OK(restore(restored, stored(governor), kStart));
    EFG_CHECK_EQ(restored.flow_count(), 1u);
    EFG_CHECK_EQ(restored.last_tick(), flow.cursor);
    Stream again{restored, FlowId{1}, flow.cursor};
    EFG_CHECK_EQ(again.look(flow.cursor).state, ElephantState::Suspended);
}

EFG_TEST(contract_governor, a_retired_generation_stays_retired_after_a_restart) {
    GovernorConfig config;
    config.max_flows = 1;
    Governor governor(config);
    install(governor);
    Stream retired = stream(governor, 1);
    (void)retired.push(3000);
    EFG_CHECK_STATUS_OK(governor.complete_flow(FlowId{1}, kFirst, retired.cursor));
    (void)stream(governor, 2).push(3000);
    EFG_CHECK_EQ(governor.counters().flow_evictions, 1u);
    // Twice, so that the list survives a store that was itself restored.
    Governor once;
    EFG_CHECK_STATUS_OK(restore(once, stored(governor), kStart + 20));
    Governor twice;
    twice.set_incarnation(boot(3, 3));
    const std::vector<std::byte> bytes = stored(once);
    ByteReader reader(bytes);
    EFG_CHECK_STATUS_OK(twice.deserialize(reader, kStart + 30));
    EFG_CHECK_EQ(twice.submit_evidence(retired.next(3000)).code(), StatusCode::Stale);
}

EFG_TEST(contract_governor, a_stream_of_the_first_revision_still_loads) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    std::vector<std::byte> bytes = stored(governor);
    if (bytes[4] == std::byte{2}) {
        // The first revision ended before the count of the retired generations.
        bytes[4] = std::byte{1};
        bytes.resize(bytes.size() - 8);
    }
    Governor restored;
    EFG_CHECK_STATUS_OK(restore(restored, bytes, flow.cursor));
    EFG_CHECK_EQ(restored.flow_count(), 1u);
}

EFG_TEST(contract_governor, a_refused_restore_leaves_nothing_behind) {
    Governor governor;
    install(governor);
    EFG_CHECK_EQ(stream(governor, 1).qualify(9000), ElephantState::Elephant);
    const std::vector<std::byte> bytes = stored(governor);
    for (const std::size_t missing : {std::size_t{1}, std::size_t{12}, std::size_t{400}}) {
        Governor restored;
        EFG_CHECK(!restore(restored, std::span<const std::byte>(bytes.data(), bytes.size() - missing),
                           kStart + 50)
                       .ok());
        EFG_CHECK_EQ(restored.flow_count(), 0u);
        EFG_CHECK_EQ(restored.intents().live_count(), 0u);
        EFG_CHECK(restored.policy() == nullptr);
    }
}

EFG_TEST(contract_governor, the_gap_and_the_dropped_windows_survive_a_restart) {
    GovernorConfig config;
    config.samples_per_flow = 2;
    Governor governor(config);
    install(governor);
    Stream gapped = stream(governor, 1);
    (void)gapped.qualify();
    gapped.cursor += 500;
    EFG_CHECK_EQ(gapped.push(3000), ElephantState::Suspended);
    const FlowLedger* before = governor.ledger(FlowId{1}, kFirst);
    EFG_REQUIRE(before != nullptr);
    EFG_CHECK(before->gap_detected());
    EFG_CHECK(before->measurements().dropped_windows > 0);
    Governor restored(config);
    EFG_CHECK_STATUS_OK(restore(restored, stored(governor), gapped.cursor));
    const FlowLedger* after = restored.ledger(FlowId{1}, kFirst);
    EFG_REQUIRE(after != nullptr);
    EFG_CHECK(after->gap_detected());
    EFG_CHECK_EQ(after->measurements().dropped_windows, before->measurements().dropped_windows);
}

EFG_TEST(contract_governor, replayed_input_does_not_bring_authority_back) {
    // What a journal without a snapshot does: the same input again, under a new boot.
    Governor governor;
    install(governor);
    governor.set_incarnation(boot(2, 2));
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(9000), ElephantState::Elephant);
    EFG_CHECK(governor.intents().live_count() > 0);
    revalidate(governor, flow.cursor + 5);
    EFG_CHECK_EQ(governor.intents().live_count(), 0u);
    EFG_CHECK_EQ(governor.counters().restored_flows_requiring_revalidation, 1u);
    EFG_CHECK_EQ(flow.look(flow.cursor + 5).state, ElephantState::Suspended);
    // A second call finds nothing new to count.
    revalidate(governor, flow.cursor + 5);
    EFG_CHECK_EQ(governor.counters().restored_flows_requiring_revalidation, 1u);
    EFG_CHECK_EQ(flow.push(9000), ElephantState::Elephant);
}

EFG_TEST(contract_governor, a_replay_behind_a_snapshot_is_not_fresh_evidence) {
    Governor governor;
    install(governor);
    Stream flow = stream(governor, 1);
    EFG_CHECK_EQ(flow.qualify(), ElephantState::Elephant);
    const std::vector<std::byte> bytes = stored(governor);
    Governor restored;
    EFG_CHECK_STATUS_OK(restore(restored, bytes, flow.cursor + 10));
    // The journal behind the snapshot holds one more window of the old incarnation.
    (void)restored.submit_evidence(flow.next(3000));
    revalidate(restored, flow.cursor);
    const StatusOr<FlowClassification> found =
        restored.classification(FlowId{1}, kFirst, flow.cursor);
    EFG_CHECK_OK(found);
    EFG_CHECK_EQ(found.value().state, ElephantState::Suspended);
    EFG_CHECK_EQ(restored.intents().live_count(), 0u);
    EFG_CHECK_EQ(restored.counters().restored_flows_requiring_revalidation, 1u);
}
