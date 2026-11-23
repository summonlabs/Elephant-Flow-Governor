// Elephant Flow Governor - core primitive tests.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include "efg/efg.hpp"
#include "test_harness.hpp"

using namespace efg;

EFG_TEST(checked, add_sub_mul_overflow_are_detected) {
    u64 out = 0;
    EFG_CHECK(!add_overflow(1, 2, out));
    EFG_CHECK_EQ(out, 3u);
    EFG_CHECK(add_overflow(UINT64_MAX, 1, out));
    EFG_CHECK(!sub_overflow(5, 3, out));
    EFG_CHECK_EQ(out, 2u);
    EFG_CHECK(sub_overflow(3, 5, out));
    EFG_CHECK(!mul_overflow(1ull << 32, 1ull << 31, out));
    EFG_CHECK_EQ(out, 1ull << 63);
    EFG_CHECK(mul_overflow(1ull << 32, 1ull << 32, out));
}

EFG_TEST(checked, mul_div_is_exact_and_refuses_overflow) {
    u64 out = 0;
    EFG_CHECK(mul_div(10000, 3000, 10000, out));
    EFG_CHECK_EQ(out, 3000u);
    EFG_CHECK(mul_div(7, 3, 2, out));
    EFG_CHECK_EQ(out, 10u);  // floor(21/2)
    EFG_CHECK(!mul_div(1, 1, 0, out));
    EFG_CHECK(mul_div(UINT64_MAX, 1, 1, out));
    EFG_CHECK_EQ(out, UINT64_MAX);
    // A product that needs the full 128 bit intermediate.
    EFG_CHECK(mul_div(1ull << 62, 4, 2, out));
    EFG_CHECK_EQ(out, 1ull << 63);
    EFG_CHECK(!mul_div(UINT64_MAX, UINT64_MAX, 1, out));
    EFG_CHECK(mul_div(UINT64_MAX, UINT64_MAX, UINT64_MAX, out));
    EFG_CHECK_EQ(out, UINT64_MAX);
}

EFG_TEST(checked, basis_points_helpers) {
    u64 out = 0;
    EFG_CHECK(apply_basis_points(1000, 2500, out));
    EFG_CHECK_EQ(out, 250u);
    EFG_CHECK(!apply_basis_points(1000, 20000, out));
    EFG_CHECK_EQ(to_basis_points(0, 0), 0u);
    EFG_CHECK_EQ(to_basis_points(50, 100), 5000u);
    EFG_CHECK_EQ(to_basis_points(200, 100), 10000u);
}

EFG_TEST(hash, crc32c_matches_the_castagnoli_check_value) {
    const char* text = "123456789";
    const auto bytes = std::span<const std::byte>(reinterpret_cast<const std::byte*>(text), 9);
    EFG_CHECK_EQ(crc32c(bytes), 0xE3069283u);
    Crc32c incremental;
    incremental.update(bytes.first(4));
    incremental.update(bytes.subspan(4));
    EFG_CHECK_EQ(incremental.value(), 0xE3069283u);
}

EFG_TEST(hash, stable_hash_is_order_sensitive_and_repeatable) {
    const u64 a = stable_hash64("alpha");
    const u64 b = stable_hash64("alpha");
    const u64 c = stable_hash64("alphb");
    EFG_CHECK_EQ(a, b);
    EFG_CHECK(a != c);
    Hasher hasher;
    hasher.write_u32(1);
    hasher.write_u32(2);
    Hasher other;
    other.write_u32(2);
    other.write_u32(1);
    EFG_CHECK(hasher.finish() != other.finish());
}

EFG_TEST(hash, byte_writer_refuses_to_grow_past_its_ceiling) {
    ByteWriter writer(8);
    EFG_CHECK(writer.write_u32(1));
    EFG_CHECK(writer.write_u32(2));
    EFG_CHECK(!writer.write_u8(3));
    EFG_CHECK(writer.overflowed());
    EFG_CHECK_EQ(writer.buffer().size(), 8u);

    ByteWriter empty(0);
    EFG_CHECK(!empty.write_u8(1));
}

EFG_TEST(hash, byte_reader_rejects_short_reads_and_bad_booleans) {
    const std::byte data[4] = {std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}};
    ByteReader reader(std::span<const std::byte>(data, 4));
    u32 value = 0;
    u8 byte = 0;
    EFG_CHECK(reader.read_u32(value));
    EFG_CHECK_EQ(value, 1u);
    EFG_CHECK(!reader.read_u8(byte));
    EFG_CHECK(reader.at_end());

    const std::byte bad[1] = {std::byte{7}};
    ByteReader boolean_reader(std::span<const std::byte>(bad, 1));
    bool flag = false;
    EFG_CHECK(!boolean_reader.read_bool(flag));
}

EFG_TEST(identity, strong_ids_are_distinct_types_with_absent_zero) {
    const FlowId flow{7};
    EFG_CHECK(flow.valid());
    EFG_CHECK_EQ(flow.value(), 7u);
    const FlowId absent;
    EFG_CHECK(!absent.valid());
    EFG_CHECK(absent.absent());
    EFG_CHECK(FlowId{1} < FlowId{2});
}

EFG_TEST(identity, generation_advances_and_refuses_to_wrap) {
    Generation generation = Generation::initial();
    EFG_CHECK_EQ(generation.value(), 1u);
    EFG_CHECK_OK(generation.next());
    generation = generation.next().value();
    EFG_CHECK_EQ(generation.value(), 2u);
    const Generation exhausted{UINT64_MAX};
    EFG_CHECK_EQ(exhausted.next().code(), StatusCode::Overflow);
    EFG_CHECK(!Generation{}.valid());
}

EFG_TEST(identity, epoch_counter_advances_monotonically) {
    EpochCounter counter{EpochId{5}};
    EFG_CHECK_EQ(counter.current().value(), 5u);
    EFG_CHECK_OK(counter.advance());
    EFG_CHECK_EQ(counter.current().value(), 6u);
    counter.force(EpochId{UINT64_MAX});
    EFG_CHECK_EQ(counter.advance().code(), StatusCode::Overflow);
}

EFG_TEST(tick, validity_windows_are_half_open_and_fail_closed) {
    EFG_CHECK_OK(make_validity(10, 5));
    const ValidityWindow window = make_validity(10, 5).value();
    EFG_CHECK(window.contains(10));
    EFG_CHECK(window.contains(14));
    EFG_CHECK(!window.contains(15));
    EFG_CHECK(!window.contains(9));
    EFG_CHECK_EQ(evaluate_freshness(window, 15), FreshnessVerdict::Expired);
    EFG_CHECK_EQ(evaluate_freshness(window, 9), FreshnessVerdict::NotYetValid);
    EFG_CHECK_EQ(evaluate_freshness(ValidityWindow{5, 5}, 5), FreshnessVerdict::Malformed);
    EFG_CHECK(!is_fresh(ValidityWindow{}, 0));
    EFG_CHECK_EQ(make_validity(0, 0).code(), StatusCode::InvalidArgument);
    EFG_CHECK_EQ(make_validity(UINT64_MAX, 1).code(), StatusCode::Overflow);
}

EFG_TEST(tick, tick_guard_refuses_regression) {
    TickGuard guard;
    EFG_CHECK_STATUS_OK(guard.observe(10));
    EFG_CHECK_STATUS_OK(guard.observe(10));
    EFG_CHECK_STATUS_OK(guard.observe(11));
    EFG_CHECK_EQ(guard.observe(5).code(), StatusCode::Stale);
    guard.reset();
    EFG_CHECK_STATUS_OK(guard.observe(1));
}

EFG_TEST(tri, kleene_logic_preserves_unknown) {
    EFG_CHECK_EQ(tri_and(Tri::True, Tri::Unknown), Tri::Unknown);
    EFG_CHECK_EQ(tri_and(Tri::False, Tri::Unknown), Tri::False);
    EFG_CHECK_EQ(tri_or(Tri::True, Tri::Unknown), Tri::True);
    EFG_CHECK_EQ(tri_or(Tri::False, Tri::Unknown), Tri::Unknown);
    EFG_CHECK_EQ(tri_not(Tri::Unknown), Tri::Unknown);
    EFG_CHECK_EQ(tri_not(Tri::True), Tri::False);
}

EFG_TEST(text, parsing_is_strict_and_formatting_is_stable) {
    u64 value = 0;
    EFG_CHECK(parse_u64("12345", value));
    EFG_CHECK_EQ(value, 12345u);
    EFG_CHECK(!parse_u64("", value));
    EFG_CHECK(!parse_u64("-1", value));
    EFG_CHECK(!parse_u64("1a", value));
    EFG_CHECK(!parse_u64(" 1", value));
    EFG_CHECK(!parse_u64("99999999999999999999999", value));
    EFG_CHECK_EQ(to_decimal(0), std::string{"0"});
    EFG_CHECK_EQ(to_fixed(1234, 2), std::string{"12.34"});
    EFG_CHECK_EQ(to_fixed(5, 2), std::string{"0.05"});
    EFG_CHECK_EQ(to_percent(1234), std::string{"12.34%"});
    EFG_CHECK_EQ(truncate_utf8("abcdef", 3), std::string{"abc"});
    EFG_CHECK_EQ(split("a,b,,c", ',').size(), 4u);
    EFG_CHECK(is_identifier("policy-1.0"));
    EFG_CHECK(!is_identifier("policy 1"));
}

EFG_TEST(text, json_escaping_is_structural) {
    const char quote = static_cast<char>(34);
    const char slash = static_cast<char>(92);
    const char newline = static_cast<char>(10);
    const char control = static_cast<char>(1);

    std::string input;
    input.push_back('a');
    input.push_back(quote);
    input.push_back('b');
    input.push_back(slash);
    input.push_back('c');
    input.push_back(newline);
    input.push_back('d');

    std::string expected;
    expected.push_back(quote);
    expected.push_back('a');
    expected.push_back(slash);
    expected.push_back(quote);
    expected.push_back('b');
    expected.push_back(slash);
    expected.push_back(slash);
    expected.push_back('c');
    expected.push_back(slash);
    expected.push_back('n');
    expected.push_back('d');
    expected.push_back(quote);

    std::string out;
    append_json_string(out, input);
    EFG_CHECK_EQ(out, expected);

    std::string escaped_control;
    append_json_string(escaped_control, std::string(1, control));
    EFG_CHECK_EQ(escaped_control.size(), 8u);
    EFG_CHECK_EQ(escaped_control[1], slash);
    EFG_CHECK_EQ(escaped_control[2], 'u');
}

EFG_TEST(status, codes_render_and_classify_retryability) {
    EFG_CHECK_EQ(to_string(StatusCode::IntegrityFailure), std::string_view{"IntegrityFailure"});
    EFG_CHECK(is_retryable(StatusCode::Stale));
    EFG_CHECK(!is_retryable(StatusCode::Corrupt));
    EFG_CHECK(is_integrity_failure(StatusCode::Corrupt));
    EFG_CHECK(!is_integrity_failure(StatusCode::Stale));
    const Status status{StatusCode::Corrupt, "bad"};
    EFG_CHECK_EQ(status.to_string(), std::string{"Corrupt: bad"});
}
