/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#ifndef GENOGROVE_CLI_HANDLERS_BED_HPP
#define GENOGROVE_CLI_HANDLERS_BED_HPP

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <genogrove/data_type/interval.hpp>
#include <genogrove/data_type/key.hpp>
#include <genogrove/data_type/registry.hpp>
#include <genogrove/io/bed_reader.hpp>
#include <genogrove/structure/grove/grove.hpp>
#include <handlers/name_map.hpp>

namespace handlers {
namespace bed {

namespace gdt = genogrove::data_type;
namespace ggs = genogrove::structure;
namespace gio = genogrove::io;

// The chromosome names of a BED index. A record holds the number of its name,
// so a name is stored one time. In a .gg file the registry is before the grove.
// It is one table for the process: a run of the CLI holds one BED index.
struct chrom_tag {};
using chrom_registry = gdt::registry<std::string, chrom_tag>;

// The payload of one BED record in an index. A BED3 record costs one empty
// string, not the six optionals of bed_entry. Start and end are in the key
// interval only.
struct bed_record {
    // Number of the name in chrom_registry. The default must be a number that a
    // reader accepts: the inner keys of the tree hold a default record.
    uint32_t chrom_id = 0;
    std::string rest;  // columns 4 and up as they are in the file; empty for BED3

    [[nodiscard]] const std::string& chrom() const {
        return chrom_registry::instance().get(chrom_id);
    }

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

// Insert BED file entries into an empty grove: the records of each chromosome
// are collected and built into a tree in one step (bulk insert). A tree is built
// when a long run of its chromosome ends, so a file with long runs has one long
// list in memory at a time; entries of a chromosome that comes back after that
// are sorted and inserted one by one. When sorted is true, each entry is
// appended directly, which needs less memory — an entry that starts before the
// one before it on its chromosome throws `std::runtime_error`. A grove that has
// keys already is not supported: the bulk insert appends to a tree and does not
// check the order.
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
inline void print_bed_result(std::string& row, const gdt::key<gdt::interval, bed_record>& key) {
    row += key.get_data().chrom();
    row += '\t';
    row += std::to_string(key.get_value().get_start());
    row += '\t';
    row += std::to_string(key.get_value().get_end() + 1);  // BED end is exclusive
}

} // namespace bed
} // namespace handlers

#endif //GENOGROVE_CLI_HANDLERS_BED_HPP
