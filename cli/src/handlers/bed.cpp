/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#include <handlers/bed.hpp>

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include <genogrove/data_type/serialization_traits.hpp>
#include <genogrove/utility/le_io.hpp>
#include <genogrove/utility/tokenizer.hpp>

namespace handlers {
namespace bed {

namespace ggu = genogrove::utility;

std::optional<char> bed_record::strand() const {
    const std::string_view text(rest);
    size_t pos = 0;
    (void)ggu::next_field(text, pos);  // name
    (void)ggu::next_field(text, pos);  // score
    const auto field = ggu::next_field(text, pos);
    return field && !field->empty() ? std::optional<char>(field->front()) : std::nullopt;
}

void bed_record::serialize(std::ostream& os) const {
    ggu::write_le(os, chrom_id);
    gdt::serializer<std::string>::write(os, rest);
}

bed_record bed_record::deserialize(std::istream& is) {
    bed_record record;
    ggu::read_le(is, record.chrom_id);
    if (!is || !chrom_registry::instance().contains(record.chrom_id)) {
        throw std::runtime_error(
            "Failed to deserialize BED record: the chromosome number is not in the index; "
            "please re-create the index");
    }
    record.rest = gdt::serializer<std::string>::read(is);
    return record;
}

namespace {

void add_name(name_to_key_map* name_map, gdt::key<gdt::interval, bed_record>* key_ptr) {
    if (!name_map) {
        return;
    }
    if (const std::string_view name_view = key_ptr->get_data().name(); !name_view.empty()) {
        auto [it, inserted] = name_map->emplace(name_view, key_ptr);
        if (!inserted) {
            throw std::runtime_error(
                "Error: duplicate BED name '" + std::string(name_view) +
                "' (names must be unique to use --links)");
        }
    }
}

// The records of one chromosome that are not in the grove yet.
struct pending_chrom {
    std::vector<std::pair<gdt::interval, bed_record>> records;
    bool built = false;
};

// A run of this many records shows that the file is grouped by chromosome. A shorter run
// (a shuffled file) must not start a tree: all later records would go in one by one.
constexpr size_t min_eager_run = 16384;

// Put the records of one chromosome into the grove and free the list. The first call builds
// the tree in one step. A chromosome that comes back later in the file has a tree already,
// and the bulk insert cannot merge into it, so those records go in one by one. They are
// sorted first: inserts in sorted order are about three times faster than in file order.
void flush(ggs::grove<gdt::interval, bed_record, std::string>& grove, const std::string& chrom,
           pending_chrom& pending, name_to_key_map* name_map) {
    if (pending.records.empty()) {
        return;
    }
    if (!pending.built) {
        for (auto* key_ptr : grove.insert_data(chrom, std::move(pending.records), ggs::bulk)) {
            add_name(name_map, key_ptr);
        }
        pending.built = true;
    } else {
        std::sort(pending.records.begin(), pending.records.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& [iv, record] : pending.records) {
            add_name(name_map, grove.insert_data(chrom, iv, std::move(record)));
        }
    }
    // A swap gives the memory back; clear() or `= {}` can keep it.
    decltype(pending.records)().swap(pending.records);
}

} // namespace

void grove_insert(
    ggs::grove<gdt::interval, bed_record, std::string>& grove,
    const std::string& filepath,
    bool sorted,
    name_to_key_map* name_map
) {
    gio::bed_reader reader(filepath);

    // Records of one chromosome come in runs: ask the registry only at a change.
    std::string last_chrom;
    uint32_t chrom_id = 0;
    // Without `sorted`: one list for each chromosome, and one bulk build for each list. This
    // is much faster than one insert for each record. A list goes into the grove when a long
    // run of its chromosome ends, or at the end of the file.
    std::map<std::string, pending_chrom> pending_by_chrom;
    pending_chrom* pending = nullptr;
    size_t run_length = 0;
    // With `sorted`: the last start of each chromosome. A record with a smaller start would go
    // into the last leaf all the same, and the tree would be wrong. The ends need no order:
    // the search uses only the order of the starts.
    std::map<std::string, size_t> last_start_by_chrom;
    size_t* chrom_last_start = nullptr;
    for (const auto& entry : reader) {
        gdt::interval iv = entry.to_interval();
        if (last_chrom.empty() || entry.chrom != last_chrom) {
            if (pending && run_length >= min_eager_run) {
                flush(grove, last_chrom, *pending, name_map);
            }
            run_length = 0;
            last_chrom = entry.chrom;
            chrom_id = chrom_registry::instance().intern(entry.chrom);
            if (sorted) {
                chrom_last_start =
                    &last_start_by_chrom.try_emplace(entry.chrom, entry.start).first->second;
            } else {
                pending = &pending_by_chrom[entry.chrom];
            }
        }
        bed_record record{chrom_id, std::string(reader.extra_fields())};
        if (sorted) {
            if (entry.start < *chrom_last_start) {
                throw std::runtime_error(
                    "Error: the input is not sorted by start (-s/--sorted): " + entry.chrom +
                    "\t" + std::to_string(entry.start) + "\t" + std::to_string(entry.end) +
                    " comes after start " + std::to_string(*chrom_last_start) +
                    "; sort the file or run without -s");
            }
            *chrom_last_start = entry.start;
            add_name(name_map,
                     grove.insert_data(entry.chrom, iv, std::move(record), ggs::sorted));
        } else {
            pending->records.emplace_back(iv, std::move(record));
            ++run_length;
        }
    }
    for (auto& [chrom, chrom_pending] : pending_by_chrom) {
        flush(grove, chrom, chrom_pending, name_map);
    }
}

} // namespace bed
} // namespace handlers
