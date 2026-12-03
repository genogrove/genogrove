/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#ifndef GENOGROVE_CLI_HANDLERS_BED_HPP
#define GENOGROVE_CLI_HANDLERS_BED_HPP

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <genogrove/data_type/interval.hpp>
#include <genogrove/data_type/key.hpp>
#include <genogrove/io/bed_reader.hpp>
#include <genogrove/structure/grove/grove.hpp>
#include <handlers/name_map.hpp>

namespace handlers {
namespace bed {

namespace gdt = genogrove::data_type;
namespace ggs = genogrove::structure;
namespace gio = genogrove::io;

// The payload of one BED record in an index. Columns 4 and up stay one text, so
// a BED3 record costs one empty string and not the six optionals of bed_entry.
struct bed_record {
    std::string chrom;
    size_t start = 0;  // 0-based
    size_t end = 0;    // exclusive
    std::string rest;  // columns 4 and up as they are in the file; empty for BED3

    // Column 4; empty when the record has none.
    [[nodiscard]] std::string_view name() const {
        return std::string_view(rest).substr(0, rest.find('\t'));
    }
    // Column 6; no value when the record has none.
    [[nodiscard]] std::optional<char> strand() const;

    void serialize(std::ostream& os) const;
    [[nodiscard]] static bed_record deserialize(std::istream& is);
};

// BED links match on column 4 (bed_record::name). See handlers/name_map.hpp.
using name_to_key_map = handlers::name_to_key_map<bed_record>;

// Insert BED file entries into a grove. When sorted is true, entries are
// inserted via the sorted-append fast path — the caller asserts the file is
// already ordered.
//
// When name_map is non-null, each inserted entry's column-4 name is recorded
// alongside the key pointer returned by `insert_data()`. Records without a
// name are silently omitted from the map (no link can reference them). A
// duplicate name across two records throws `std::runtime_error`, since
// `--links` requires every reachable name to resolve to exactly one interval.
void grove_insert(
    ggs::grove<gdt::interval, bed_record, std::string>& grove,
    const std::string& filepath,
    bool sorted = false,
    name_to_key_map* name_map = nullptr
);

// Iterate a BED query file, invoking cb(interval, chrom) for each record. The
// interval is in the CLI's canonical 0-based-inclusive space (bed_entry::to_interval
// handles the half-open -> closed conversion). Split from result printing so a BED
// query can run against a target of any payload type (see run_intersect).
template <typename F>
void iterate_query(const std::string& queryfile, F&& cb) {
    gio::bed_reader reader(queryfile);
    for (const auto& query_entry : reader) {
        cb(query_entry.to_interval(), query_entry.chrom);
    }
}

// Append the fields of one BED-payload hit to `row` (no trailing newline, so
// the caller can embed it in a wider row — see the --hops output in
// run_intersect). The output format tracks the target payload type,
// independent of the query type.
inline void print_bed_result(std::string& row, const bed_record& payload) {
    row += payload.chrom;
    row += '\t';
    row += std::to_string(payload.start);
    row += '\t';
    row += std::to_string(payload.end);
}

} // namespace bed
} // namespace handlers

#endif //GENOGROVE_CLI_HANDLERS_BED_HPP
