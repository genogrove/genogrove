/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#ifndef GENOGROVE_CLI_HANDLERS_QUERYABLE_HPP
#define GENOGROVE_CLI_HANDLERS_QUERYABLE_HPP

#include <string_view>

#include <genogrove/data_type/interval.hpp>

namespace handlers {

namespace gdt = genogrove::data_type;

// A grove-like type the intersect runner can query: it exposes
// intersect(interval, index), overlaps_any(interval, index) for --unique, plus
// the forward/reverse edge walk the --hops traversal uses. Satisfied by both
// the in-memory grove<> and the partial-read grove_view<>, so run_intersect is
// written once over either and a non-grove argument fails at the boundary
// instead of deep in the body.
template <typename G>
concept interval_queryable = requires(G& g, const gdt::interval& q, std::string_view idx) {
    g.intersect(q, idx);
    g.overlaps_any(q, idx);
    g.get_neighbors(*g.intersect(q, idx).get_keys().begin());
    g.get_in_neighbors(*g.intersect(q, idx).get_keys().begin());
};

} // namespace handlers

#endif // GENOGROVE_CLI_HANDLERS_QUERYABLE_HPP
