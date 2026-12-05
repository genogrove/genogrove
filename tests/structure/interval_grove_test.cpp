/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

// Google Test
#include <gtest/gtest.h>

// Test base
#include "key_type_grove_test.hpp"

// genogrove
#include <genogrove/data_type/interval.hpp>
#include <genogrove/structure/grove/grove.hpp>
#include <genogrove/structure/grove/node.hpp>
#include <genogrove/utility/ranges.hpp>

// standard
#include <algorithm>
#include <numeric>
#include <random>
#include <span>
#include <variant>

namespace gst = genogrove::structure;
namespace gdt = genogrove::data_type;
namespace ggu = genogrove::utility;

// =============================================================================
// Traits Specialization for gdt::interval (define ONCE)
// =============================================================================

template<>
struct grove_test_traits<gdt::interval, int> {
    static std::vector<std::pair<gdt::interval, int>> generate_test_data(size_t count) {
        std::vector<std::pair<gdt::interval, int>> data;
        // Generate non-overlapping intervals with 50bp gap between them
        for (size_t i = 0; i < count; ++i) {
            size_t start = i * 100;
            size_t end = start + 50;
            data.push_back({{start, end}, static_cast<int>(i)});
        }
        return data;
    }

    static query_overlap_expectation<gdt::interval>
    create_overlapping_query(const std::vector<std::pair<gdt::interval, int>>& test_data) {
        if (test_data.size() < 2) {
            gdt::interval query{test_data[0].first.get_start() + 10,
                               test_data[0].first.get_end() - 10};
            return {query, {0}};
        }

        // Create query that overlaps with multiple intervals (indices 1, 2, 3)
        size_t start_idx = 1;
        size_t end_idx = std::min(size_t(3), test_data.size() - 1);

        size_t query_start = test_data[start_idx].first.get_start() + 20;
        size_t query_end = test_data[end_idx].first.get_start() + 20;

        // Collect all expected overlapping indices
        std::vector<size_t> expected_indices;
        gdt::interval query{query_start, query_end};
        for (size_t i = 0; i < test_data.size(); ++i) {
            if (gdt::interval::overlaps(test_data[i].first, query)) {
                expected_indices.push_back(i);
            }
        }

        return {query, expected_indices};
    }

    static query_overlap_expectation<gdt::interval>
    create_non_overlapping_query(const std::vector<std::pair<gdt::interval, int>>& test_data) {
        if (test_data.empty()) {
            return {gdt::interval{0, 10}, {}};
        }

        // Create query in the gap between test_data[0] and test_data[1]
        size_t start = test_data[0].first.get_end() + 10;
        size_t end = test_data.size() > 1
            ? test_data[1].first.get_start() - 10
            : start + 20;

        return {gdt::interval{start, end}, {}};
    }
};

// =============================================================================
// Instantiate Typed Tests for interval
// =============================================================================

// Register gdt::interval for typed testing - all standard tests run automatically!
using IntervalTestTypes = ::testing::Types<gdt::interval>;
INSTANTIATE_TYPED_TEST_SUITE_P(Interval, grove_typed_test, IntervalTestTypes);

// =============================================================================
// Regression: unsorted insert into a tree deeper than two levels (#517)
// =============================================================================

// A small order with many keys forces several levels. Routing used to compare
// each key against its child's bounding box, whose start is that subtree's
// MINIMUM, so out-of-order keys were pushed one child too far right per level.
// The keys stayed reachable by a full scan but not by a point query, and every
// per-node invariant still held — only the global leaf order broke.
TEST(interval_grove_unsorted_insert, deep_tree_stays_globally_sorted) {
    constexpr int order = 3;
    constexpr int key_count = 500;

    gst::grove<gdt::interval, int> grove(order);

    std::vector<int> positions(key_count);
    std::iota(positions.begin(), positions.end(), 0);
    std::shuffle(positions.begin(), positions.end(), std::mt19937{42});

    for (int position : positions) {
        grove.insert_data("chr1", gdt::interval(position * 100, position * 100 + 50), position);
    }

    // Structural invariants, global leaf-chain order, cached routing maxima,
    // and reachability of every leaf key via intersect().
    validate_grove_index(grove, "chr1", order);

    // The reported symptom: a query for a key's own coordinates missed it.
    for (int position : positions) {
        auto result = grove.intersect(gdt::interval(position * 100, position * 100 + 50), "chr1");
        EXPECT_EQ(result.get_keys().size(), 1u)
            << "point query missed the key at position " << position;
    }
}

// =============================================================================
// Bulk insert: a list that the caller gives away is moved, a kept list is copied
// =============================================================================

// The text is longer than the buffer inside a std::string, so a move takes it
// out of the list and a wrong move shows as wrong or empty text.
TEST(interval_grove_bulk_insert, rvalue_list_is_moved_and_lvalue_list_is_kept) {
    constexpr int order = 3;
    constexpr int batch = 20;
    using record_list = std::vector<std::pair<gdt::interval, std::string>>;

    const auto text = [](int i) {
        return "record text that does not fit into a short string " + std::to_string(i);
    };
    const auto make_list = [&](int first) {
        record_list list;
        for (int i = first; i < first + batch; ++i) {
            list.emplace_back(gdt::interval(i * 100, i * 100 + 50), text(i));
        }
        return list;
    };

    gst::grove<gdt::interval, std::string> grove(order);

    record_list kept_build = make_list(0);
    grove.insert_data("chr1", kept_build, gst::sorted, gst::bulk);  // bottom-up build
    EXPECT_EQ(kept_build, make_list(0));

    record_list kept_append = make_list(batch);
    grove.insert_data("chr1", kept_append, gst::sorted, gst::bulk);  // append
    EXPECT_EQ(kept_append, make_list(batch));

    // A span is an rvalue, but the list behind it is the caller's.
    record_list kept_span = make_list(0);
    grove.insert_data("chr4", std::span(kept_span), gst::sorted, gst::bulk);
    grove.insert_data("chr5", std::span(kept_span), gst::bulk);
    EXPECT_EQ(kept_span, make_list(0));

    // A moved text keeps its buffer, so each key must hold the buffer of its list record.
    const auto expect_moved = [&](const std::string& index, record_list list, auto... tags) {
        std::vector<const void*> buffers;
        for (const auto& record : list) {
            buffers.push_back(record.second.data());
        }
        const auto keys = grove.insert_data(index, std::move(list), tags...);
        ASSERT_EQ(keys.size(), buffers.size());
        for (size_t i = 0; i < keys.size(); ++i) {
            EXPECT_EQ(static_cast<const void*>(keys[i]->get_data().data()), buffers[i])
                << index << " record " << i;
        }
    };
    expect_moved("chr1", make_list(2 * batch), gst::sorted, gst::bulk);  // append
    expect_moved("chr2", make_list(0), gst::sorted, gst::bulk);  // bottom-up build
    expect_moved("chr3", make_list(0), gst::bulk);  // sorts, then bottom-up build

    const auto expect_text = [&](const std::string& index, int count) {
        validate_grove_index(grove, index, order);
        for (int i = 0; i < count; ++i) {
            const auto result = grove.intersect(gdt::interval(i * 100, i * 100 + 50), index);
            ASSERT_EQ(result.get_keys().size(), 1u) << index << " record " << i;
            EXPECT_EQ(result.get_keys()[0]->get_data(), text(i)) << index << " record " << i;
        }
    };
    expect_text("chr1", 3 * batch);
    expect_text("chr2", batch);
    expect_text("chr3", batch);
    expect_text("chr4", batch);
    expect_text("chr5", batch);
}

// =============================================================================
// Example: How to add a new data type in the future (SUPER EASY!)
// =============================================================================

/*
// To add testing for a new key type like gdt::genomic_coordinate:

// Step 1: Specialize grove_test_traits ONCE (3 static methods - ~30 lines):
template<>
struct grove_test_traits<gdt::genomic_coordinate, int> {
    static std::vector<std::pair<gdt::genomic_coordinate, int>> generate_test_data(size_t count) {
        std::vector<std::pair<gdt::genomic_coordinate, int>> data;
        for (size_t i = 0; i < count; ++i) {
            size_t start = i * 100;
            size_t end = start + 50;
            data.push_back({{start, end, '+'}, static_cast<int>(i)});
        }
        return data;
    }

    static query_overlap_expectation<gdt::genomic_coordinate>
    create_overlapping_query(const std::vector<std::pair<gdt::genomic_coordinate, int>>& test_data) {
        gdt::genomic_coordinate query{120, 320, '+'};
        std::vector<size_t> expected = {1, 2, 3};
        return {query, expected};
    }

    static query_overlap_expectation<gdt::genomic_coordinate>
    create_non_overlapping_query(const std::vector<std::pair<gdt::genomic_coordinate, int>>& test_data) {
        gdt::genomic_coordinate query{60, 80, '+'};
        return {query, {}};
    }
};

// Step 2: Register the type for typed testing (2 lines!):
using GenomicCoordinateTestTypes = ::testing::Types<gdt::genomic_coordinate>;
INSTANTIATE_TYPED_TEST_SUITE_P(GenomicCoordinate, GroveTypedTest, GenomicCoordinateTestTypes);

// That's it! ALL 9 standard tests automatically run for the new type:
// - RegularInsertWorks
// - SortedInsertWorks
// - BulkInsertReturnsHandles
// - OverlappingQueryWorks (with tracked expected indices!)
// - NonOverlappingQueryWorks
// - EdgeCreationBasic
// - LinkIfBasic
// - LinkIfConditional
// - CrossChromosomeEdges

// Total: ~32 lines to add complete testing for a new type. Zero redundancy!
*/
