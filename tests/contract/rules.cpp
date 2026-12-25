// Elephant Flow Governor - evidence, rule, intent and explanation promises.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <utility>
#include <vector>

#include "efg/efg.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

using namespace efg;
using namespace efgtest;

namespace {

RuleNode leaf(ThresholdKind kind, u64 value, ServiceClass operand = ServiceClass::Unknown) {
    return RuleNode{RuleKind::Threshold, Threshold{kind, value, operand}, {}};
}

RuleNode group(RuleKind kind, std::vector<u32> children) {
    RuleNode node;
    node.kind = kind;
    node.children = std::move(children);
    return node;
}

RuleSet rule(std::vector<RuleNode> nodes, u32 root) {
    RuleSet rules;
    rules.nodes = std::move(nodes);
    rules.root = root;
    return rules;
}

PolicyDocument policy_with(RuleSet enter) {
    PolicyDocument policy = default_policy();
    policy.enter_rule = std::move(enter);
    (void)policy.finalize();
    return policy;
}

/// Complete, contiguous evidence on a known resource.
FlowMeasurements measured(u64 rate, BasisPoints share) {
    FlowMeasurements out;
    out.evidence_present = true;
    out.evidence_contiguous = true;
    out.capacity_known = true;
    out.path_known = true;
    out.sustained_rate = rate;
    out.peak_window_rate = rate;
    out.share_of_capacity = share;
    out.share_of_available = share;
    out.service_class = ServiceClass::Standard;
    out.priority = Priority{3};
    out.protection = ProtectionState::Unprotected;
    return out;
}

/// The exit rule states that the flow still satisfies the loosened thresholds.
Tri still_holds(const RuleSet& enter, const FlowMeasurements& measurements) {
    const StatusOr<RuleSet> exit = effective_exit_rule(policy_with(enter));
    EFG_CHECK_OK(exit);
    return exit.value().evaluate(measurements);
}

GovernanceIntent intent_of(u64 attempt, Tick begin = 100, Tick end = 200) {
    GovernanceIntent intent;
    intent.attempt = AttemptId{attempt};
    intent.kind = IntentKind::RequestRateShaping;
    intent.flow = FlowId{1};
    intent.flow_generation = Generation::initial();
    intent.classification = ClassificationId{1};
    intent.classification_generation = Generation::initial();
    intent.state = IntentState::Authorized;
    intent.requested.rate_reduction_bp = 1000;
    intent.requested.duration_ticks = end - begin;
    intent.granted = intent.requested;
    intent.window = TickSpan{begin, end};
    intent.authority.epoch = EpochId{1};
    intent.authority.boot = BootId{1};
    return intent;
}

FlowSample window(u64 id, Tick begin, Tick end, u64 cumulative, u64 volume) {
    return sample(FlowId{1}, EvidenceWindowId{id}, begin, end, cumulative, volume, PathId{1},
                  Generation::initial(), id);
}

}  // namespace

// --- Arithmetic -------------------------------------------------------------

EFG_TEST(contract_rules, a_share_of_a_very_large_capacity_is_exact) {
    // The product needs more than 64 bits; the quotient does not.
    EFG_CHECK_EQ(to_basis_points(2000000000000001ull, 10000000000000000ull), 2000u);
    u64 out = 0;
    EFG_CHECK(mul_div(UINT64_MAX, 3, 4, out));
    EFG_CHECK_EQ(out, 13835058055282163711ull);
    EFG_CHECK(mul_div(UINT64_MAX - 1, UINT64_MAX - 2, UINT64_MAX, out));
    EFG_CHECK_EQ(out, UINT64_MAX - 3);
    EFG_CHECK(!mul_div(UINT64_MAX, 7, 3, out));
}

// --- Evidence ---------------------------------------------------------------

EFG_TEST(contract_rules, a_refused_window_leaves_the_ledger_unchanged) {
    FlowLedger::Limits limits;
    limits.max_bytes_per_window = 2000;
    FlowLedger ledger{FlowId{1}, Generation::initial(), limits};
    EFG_CHECK_OK(ledger.append(window(1, 100, 110, 1000, 1000)));
    EFG_CHECK_OK(ledger.append(window(2, 110, 120, 2000, 1000)));
    const u64 before = ledger.measurements().digest();
    // Behind a hole and above the ceiling: refused, so the run it does not
    // belong to has to stay as it is.
    EFG_CHECK_EQ(ledger.append(window(3, 150, 160, 9000, 5000)).code(), StatusCode::Oversized);
    EFG_CHECK_EQ(ledger.size(), std::size_t{2});
    EFG_CHECK_EQ(ledger.measurements().digest(), before);
    EFG_CHECK_OK(ledger.append(window(3, 120, 130, 3000, 1000)));
    EFG_CHECK(ledger.measurements().evidence_contiguous);
}

EFG_TEST(contract_rules, a_window_cannot_hold_more_than_the_volume_added_since_the_last) {
    FlowLedger ledger{FlowId{1}, Generation::initial(), FlowLedger::Limits{}};
    EFG_CHECK_OK(ledger.append(window(1, 100, 110, 1000, 1000)));
    EFG_CHECK_EQ(ledger.append(window(2, 150, 160, 1200, 900)).code(),
                 StatusCode::ContradictoryEvidence);
    // More than the window saw is legitimate: nobody observed the hole.
    EFG_CHECK_OK(ledger.append(window(2, 150, 160, 2500, 900)));
}

EFG_TEST(contract_rules, an_undefined_protection_state_is_refused) {
    FlowSample unprotected = window(1, 100, 110, 1000, 1000);
    unprotected.protection = static_cast<ProtectionState>(9);
    unprotected.provenance.digest = unprotected.digest();
    EFG_CHECK_EQ(unprotected.validate().code(), StatusCode::InvalidArgument);
}

EFG_TEST(contract_rules, an_undefined_service_class_is_refused) {
    FlowSample classless = window(1, 100, 110, 1000, 1000);
    classless.service_class = static_cast<ServiceClass>(9);
    classless.provenance.digest = classless.digest();
    EFG_CHECK_EQ(classless.validate().code(), StatusCode::InvalidArgument);
}

EFG_TEST(contract_rules, a_share_is_unknown_until_the_rate_is_measured) {
    Governor governor;
    governor.set_incarnation(boot());
    install_standard(governor);
    PolicyDocument policy = policy_with(rule({leaf(ThresholdKind::ShareOfCapacity, 300)}, 0));
    policy.generation = Generation{2};
    EFG_CHECK_STATUS_OK(policy.finalize());
    EFG_CHECK_STATUS_OK(governor.submit_policy(policy));
    WindowFeeder feeder(governor, FlowId{1}, 10);
    // One window is an observation, not a sustained rate, and a share of the
    // capacity is that rate over the capacity.
    EFG_CHECK_EQ(feeder.push(3000), ElephantState::Unknown);
    EFG_CHECK_EQ(feeder.push(3000), ElephantState::Elephant);
}

// --- Capacity and paths -----------------------------------------------------

EFG_TEST(contract_rules, a_reroute_needs_a_new_path_generation) {
    PathTable table;
    EFG_CHECK_STATUS_OK(table.submit(path(PathId{1}, {ResourceId{1}}, kStart)));
    EFG_CHECK(!table.submit(path(PathId{1}, {ResourceId{2}}, kStart + 5)).ok());
    EFG_REQUIRE(table.find(PathId{1}) != nullptr);
    EFG_CHECK_EQ(table.find(PathId{1})->resources.front().value(), 1u);
    EFG_CHECK_STATUS_OK(table.submit(path(PathId{1}, {ResourceId{1}}, kStart + 5)));
    EFG_CHECK_STATUS_OK(
        table.submit(path(PathId{1}, {ResourceId{2}}, kStart + 6, 100000, Generation{2})));
}

EFG_TEST(contract_rules, a_capacity_snapshot_keeps_its_content) {
    CapacityTable table;
    EFG_CHECK_STATUS_OK(table.submit(capacity(ResourceId{1}, 1000, 100, kStart)));
    // The same snapshot identity a little later, with a tenth of the capacity.
    EFG_CHECK(!table.submit(capacity(ResourceId{1}, 100, 10, kStart + 5)).ok());
    EFG_REQUIRE(table.find(ResourceId{1}) != nullptr);
    EFG_CHECK_EQ(table.find(ResourceId{1})->capacity, 1000u);
    EFG_CHECK_STATUS_OK(table.submit(capacity(ResourceId{1}, 1000, 100, kStart + 5)));
}

EFG_TEST(contract_rules, an_expired_capacity_is_not_replaced_by_an_older_one) {
    CapacityTable capacities;
    EFG_CHECK_STATUS_OK(capacities.submit(
        capacity(ResourceId{1}, 1000, 100, kStart, 10, Generation{2}, 2)));
    EFG_CHECK_STATUS_OK(capacities.expire(kStart + 10));
    EFG_CHECK_EQ(capacities.submit(capacity(ResourceId{1}, 9000, 0, kStart, 1000, Generation{1}, 1))
                     .code(),
                 StatusCode::Stale);
    EFG_CHECK_STATUS_OK(capacities.submit(
        capacity(ResourceId{1}, 1000, 100, kStart + 20, 1000, Generation{2}, 3)));
}

EFG_TEST(contract_rules, an_expired_route_is_not_replaced_by_an_older_one) {
    PathTable paths;
    EFG_CHECK_STATUS_OK(paths.submit(path(PathId{1}, {ResourceId{2}}, kStart, 10, Generation{2})));
    EFG_CHECK_STATUS_OK(paths.expire(kStart + 10));
    EFG_CHECK_EQ(
        paths.submit(path(PathId{1}, {ResourceId{1}}, kStart, 1000, Generation{1})).code(),
        StatusCode::Stale);
    EFG_CHECK_STATUS_OK(
        paths.submit(path(PathId{1}, {ResourceId{2}}, kStart + 20, 1000, Generation{2})));
}

// --- Exit rule --------------------------------------------------------------

EFG_TEST(contract_rules, a_flow_that_still_satisfies_an_alternative_does_not_leave) {
    const RuleSet enter = rule({leaf(ThresholdKind::SustainedRate, 2000000),
                                leaf(ThresholdKind::ShareOfCapacity, 9000),
                                group(RuleKind::Any, {0, 1})},
                               2);
    EFG_CHECK_EQ(still_holds(enter, measured(3000000, 3000)), Tri::True);
    EFG_CHECK_EQ(still_holds(enter, measured(1600000, 3000)), Tri::True);
    EFG_CHECK_EQ(still_holds(enter, measured(1599999, 3000)), Tri::False);

    Governor governor;
    governor.set_incarnation(boot());
    install_standard(governor);
    PolicyDocument policy = policy_with(enter);
    policy.generation = Generation{2};
    EFG_CHECK_STATUS_OK(policy.finalize());
    EFG_CHECK_STATUS_OK(governor.submit_policy(policy));
    WindowFeeder feeder(governor, FlowId{1}, 10);
    (void)feeder.push(3000);
    for (int i = 0; i < 8; ++i) {
        EFG_CHECK_EQ(feeder.push(3000), ElephantState::Elephant);
    }
}

EFG_TEST(contract_rules, an_alternative_without_a_rate_survives_in_the_exit_rule) {
    const RuleSet enter =
        rule({leaf(ThresholdKind::ServiceClassIs, 0, ServiceClass::Standard),
              leaf(ThresholdKind::SustainedRate, 2000000), group(RuleKind::Any, {0, 1})},
             2);
    FlowMeasurements slow = measured(10, 1);
    EFG_CHECK_EQ(still_holds(enter, slow), Tri::True);
    slow.service_class = ServiceClass::BestEffort;
    EFG_CHECK_EQ(still_holds(enter, slow), Tri::False);
}

EFG_TEST(contract_rules, a_negated_threshold_is_loosened_in_its_own_direction) {
    // Large in volume but slow: the flow qualifies while its rate stays low.
    const RuleSet enter =
        rule({leaf(ThresholdKind::CumulativeBytes, 100), leaf(ThresholdKind::SustainedRate, 8000),
              group(RuleKind::Not, {1}), group(RuleKind::All, {0, 2})},
             3);
    EFG_CHECK_EQ(still_holds(enter, measured(0, 1)), Tri::True);
    EFG_CHECK_EQ(still_holds(enter, measured(9999, 1)), Tri::True);
    EFG_CHECK_EQ(still_holds(enter, measured(10000, 1)), Tri::False);
}

EFG_TEST(contract_rules, a_contention_threshold_of_one_can_be_left) {
    const RuleSet enter = rule({leaf(ThresholdKind::CompetingElephants, 1)}, 0);
    FlowMeasurements alone = measured(1000, 1);
    EFG_CHECK_EQ(still_holds(enter, alone), Tri::False);
    alone.competing_elephants = 1;
    EFG_CHECK_EQ(still_holds(enter, alone), Tri::True);
}

EFG_TEST(contract_rules, a_rule_without_rates_ends_when_it_stops_holding) {
    const RuleSet enter = rule({leaf(ThresholdKind::CumulativeBytes, 100),
                                leaf(ThresholdKind::ServiceClassIs, 0, ServiceClass::Priority),
                                group(RuleKind::All, {0, 1})},
                               2);
    FlowMeasurements flow = measured(1000, 1);
    flow.cumulative_bytes = 1000;
    EFG_CHECK_EQ(still_holds(enter, flow), Tri::False);
    flow.service_class = ServiceClass::Priority;
    EFG_CHECK_EQ(still_holds(enter, flow), Tri::True);
}

EFG_TEST(contract_rules, a_wide_rule_has_an_exit_rule) {
    std::vector<RuleNode> nodes;
    std::vector<u32> children;
    for (u32 i = 0; i < 40; ++i) {
        nodes.push_back(leaf(ThresholdKind::SustainedRate, 1000u + i));
        children.push_back(i);
    }
    nodes.push_back(group(RuleKind::All, children));
    const PolicyDocument policy = policy_with(rule(nodes, 40));
    EFG_CHECK_STATUS_OK(policy.validate());
    Governor governor;
    governor.set_incarnation(boot());
    EFG_CHECK_STATUS_OK(governor.submit_policy(policy));
}

EFG_TEST(contract_rules, a_node_outside_the_rule_does_not_decide_the_exit) {
    // The second node hangs on nothing: the enter rule never looks at it.
    const RuleSet enter =
        rule({leaf(ThresholdKind::SustainedRate, 1000), leaf(ThresholdKind::PeakRate, 900000000)},
             0);
    EFG_CHECK_EQ(still_holds(enter, measured(5000, 1)), Tri::True);
}

// --- Evaluation -------------------------------------------------------------

EFG_TEST(contract_rules, a_shared_node_is_evaluated_once) {
    std::vector<RuleNode> nodes{leaf(ThresholdKind::SustainedRate, 1000)};
    for (u32 i = 0; i < 10; ++i) {
        nodes.push_back(group(RuleKind::All, {i, i}));
    }
    const RuleSet rules = rule(nodes, 10);
    EFG_CHECK_STATUS_OK(rules.validate());
    ThresholdTrace trace;
    EFG_CHECK_EQ(rules.evaluate(measured(5000, 1), &trace), Tri::True);
    // Without this the ten levels cost a thousand evaluations, and the 32 that
    // validation allows cost four billion.
    EFG_CHECK_EQ(trace.entries.size(), std::size_t{1});
    EFG_CHECK(!trace.truncated);
}

EFG_TEST(contract_rules, a_rule_that_validates_can_be_decided) {
    // The chain is reached near the root first and at the bottom of a second
    // chain again, beyond the depth limit when it is walked twice.
    std::vector<RuleNode> nodes{leaf(ThresholdKind::SustainedRate, 1000)};
    for (u32 i = 0; i < 20; ++i) {
        nodes.push_back(group(RuleKind::All, {i}));
    }
    const u32 shared = 20;
    for (u32 i = 0; i < 20; ++i) {
        nodes.push_back(group(RuleKind::All, {shared + i}));
    }
    nodes.push_back(group(RuleKind::All, {shared, 40}));
    const RuleSet rules = rule(nodes, 41);
    EFG_CHECK_STATUS_OK(rules.validate());
    EFG_CHECK_EQ(rules.evaluate(measured(5000, 1)), Tri::True);
    EFG_CHECK_EQ(rules.evaluate(measured(10, 1)), Tri::False);
}

EFG_TEST(contract_rules, an_explained_class_test_names_the_class_it_asked_for) {
    const RuleSet rules = rule({leaf(ThresholdKind::ServiceClassIs, 0, ServiceClass::Priority)}, 0);
    ThresholdTrace trace;
    EFG_CHECK_EQ(rules.evaluate(measured(1, 1), &trace), Tri::False);
    EFG_REQUIRE(trace.entries.size() == 1);
    EFG_CHECK_EQ(trace.entries[0].threshold_value, static_cast<u64>(ServiceClass::Priority));
    EFG_CHECK_EQ(trace.entries[0].observed_value, static_cast<u64>(ServiceClass::Standard));
}

EFG_TEST(contract_rules, an_unknown_input_is_explained_as_undefined) {
    const RuleSet rules = rule({leaf(ThresholdKind::ServiceClassIs, 0, ServiceClass::Priority)}, 0);
    FlowMeasurements unknown = measured(1, 1);
    unknown.service_class = ServiceClass::Unknown;
    ThresholdTrace trace;
    EFG_CHECK_EQ(rules.evaluate(unknown, &trace), Tri::Unknown);
    EFG_REQUIRE(trace.entries.size() == 1);
    EFG_CHECK(!trace.entries[0].observed_defined);
}

EFG_TEST(contract_rules, an_undefined_class_operand_is_refused) {
    const RuleSet rules =
        rule({leaf(ThresholdKind::ServiceClassIs, 0, static_cast<ServiceClass>(9))}, 0);
    EFG_CHECK_EQ(rules.validate().code(), StatusCode::InvalidArgument);
}

EFG_TEST(contract_rules, the_excess_is_the_volume_above_the_guarantee) {
    FlowMeasurements flow = measured(3000000, 3000);
    flow.duration_ticks = 40;
    flow.retained_window_bytes = 120000;
    flow.resource_capacity = 10000000;
    flow.resource_reserved = 1000000;  // guarantees 40000 bytes in 40 ticks
    flow.resource_available = 9000000;
    EFG_CHECK_EQ(compute_impact(flow, default_policy(), 0, 0).excess_over_guarantee, 80000u);
    flow.retained_window_bytes = 40000;
    EFG_CHECK_EQ(compute_impact(flow, default_policy(), 0, 0).excess_over_guarantee, 0u);
}

// --- Intents ----------------------------------------------------------------

EFG_TEST(contract_rules, an_ended_intent_is_never_revived) {
    IntentLedger ledger;
    const StatusOr<GovernanceIntent> stored = ledger.record(intent_of(1));
    EFG_REQUIRE(stored.ok());
    const IntentId id = stored.value().id;
    EFG_CHECK_STATUS_OK(ledger.transition(id, IntentState::Active, SuppressReason::None, 150));
    EFG_CHECK_STATUS_OK(ledger.transition(id, IntentState::Revoked, SuppressReason::NoAuthority, 500));
    EFG_REQUIRE(ledger.find(id) != nullptr);
    for (const IntentState state : {IntentState::Authorized, IntentState::Clamped,
                                    IntentState::Active, IntentState::Completed}) {
        EFG_CHECK(!ledger.transition(id, state, SuppressReason::None, 150).ok());
    }
    EFG_CHECK_EQ(ledger.live_count(), std::size_t{0});
    EFG_CHECK_EQ(ledger.find(id)->state, IntentState::Revoked);
}

EFG_TEST(contract_rules, ending_an_intent_late_does_not_lengthen_its_window) {
    IntentLedger ledger;
    const StatusOr<GovernanceIntent> stored = ledger.record(intent_of(1));
    EFG_REQUIRE(stored.ok());
    const IntentId id = stored.value().id;
    EFG_CHECK_STATUS_OK(ledger.transition(id, IntentState::Revoked, SuppressReason::NoAuthority, 500));
    EFG_REQUIRE(ledger.find(id) != nullptr);
    EFG_CHECK_EQ(ledger.find(id)->window.end, 200u);
}

EFG_TEST(contract_rules, an_intent_is_not_consumed_after_its_window_closed) {
    IntentLedger ledger;
    const StatusOr<GovernanceIntent> stored = ledger.record(intent_of(1));
    EFG_REQUIRE(stored.ok());
    const IntentId id = stored.value().id;
    EFG_CHECK(!ledger.transition(id, IntentState::Active, SuppressReason::None, 200).ok());
    EFG_CHECK_STATUS_OK(ledger.transition(id, IntentState::Active, SuppressReason::None, 199));
}

EFG_TEST(contract_rules, a_repeated_attempt_returns_the_intent_as_it_stands) {
    IntentLedger ledger;
    EFG_CHECK_OK(ledger.record(intent_of(7)));
    u64 revoked = 0;
    EFG_CHECK_STATUS_OK(ledger.revoke_flow(FlowId{1}, Generation::initial(), 150, revoked));
    const StatusOr<GovernanceIntent> again = ledger.record(intent_of(7));
    EFG_REQUIRE(again.ok());
    EFG_CHECK_EQ(again.value().state, IntentState::Revoked);
    EFG_CHECK_EQ(ledger.live_count(), std::size_t{0});
    // Other content under the same attempt is still a conflict.
    EFG_CHECK_EQ(ledger.record(intent_of(7, 100, 300)).code(), StatusCode::Conflict);
}

EFG_TEST(contract_rules, ended_intents_make_room_and_live_ones_stay) {
    IntentLedger ledger{IntentLedger::Limits{3, 3}};
    const StatusOr<GovernanceIntent> living = ledger.record(intent_of(1, 100, 100000));
    EFG_REQUIRE(living.ok());
    for (u64 attempt = 2; attempt <= 40; ++attempt) {
        const StatusOr<GovernanceIntent> next = ledger.record(intent_of(attempt));
        EFG_REQUIRE(next.ok());
        EFG_CHECK_STATUS_OK(
            ledger.transition(next.value().id, IntentState::Expired, SuppressReason::None, 200));
        EFG_CHECK(ledger.size() <= 3);
    }
    EFG_REQUIRE(ledger.find(living.value().id) != nullptr);
    EFG_CHECK_EQ(ledger.find(living.value().id)->state, IntentState::Authorized);
}

EFG_TEST(contract_rules, a_flow_listing_never_hides_a_live_intent) {
    IntentLedger ledger;
    const StatusOr<GovernanceIntent> oldest = ledger.record(intent_of(1));
    EFG_REQUIRE(oldest.ok());
    for (u64 attempt = 2; attempt <= 40; ++attempt) {
        GovernanceIntent quiet = intent_of(attempt);
        quiet.kind = IntentKind::ObserveOnly;
        quiet.state = IntentState::Suppressed;
        quiet.suppressed = SuppressReason::ImpactBelowThreshold;
        EFG_CHECK_OK(ledger.record(quiet));
    }
    const StatusOr<GovernanceIntent> newest = ledger.record(intent_of(41));
    EFG_REQUIRE(newest.ok());
    const std::vector<GovernanceIntent> listed = ledger.for_flow(FlowId{1}, Generation::initial());
    EFG_CHECK_EQ(listed.size(), limits::kMaxIntentListPerFlow);
    EFG_CHECK_EQ(listed.front().id.value(), oldest.value().id.value());
    EFG_CHECK_EQ(listed.back().id.value(), newest.value().id.value());
    for (std::size_t i = 1; i < listed.size(); ++i) {
        EFG_CHECK(listed[i - 1].id < listed[i].id);
    }
    // Between them the most recent of the ended ones.
    EFG_CHECK_EQ(listed[1].id.value(), 27u);
}

// --- Text -------------------------------------------------------------------

EFG_TEST(contract_rules, json_stays_valid_for_bytes_that_are_not_utf8) {
    std::string out;
    append_json_string(out, "a\xFF" "b\xC3\xA9\xE2\x82" "c\xED\xA0\x80");
    EFG_CHECK_EQ(out, std::string{"\"a\\ufffd" "b\xC3\xA9\\ufffd\\ufffd" "c\\ufffd\\ufffd\\ufffd\""});
}
