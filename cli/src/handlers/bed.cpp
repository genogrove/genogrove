/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#include <handlers/bed.hpp>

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
    gdt::serializer<std::string>::write(os, chrom);
    ggu::write_size(os, start);
    ggu::write_size(os, end);
    gdt::serializer<std::string>::write(os, rest);
}

bed_record bed_record::deserialize(std::istream& is) {
    bed_record record;
    record.chrom = gdt::serializer<std::string>::read(is);
    ggu::read_size(is, record.start);
    ggu::read_size(is, record.end);
    record.rest = gdt::serializer<std::string>::read(is);
    return record;
}

void grove_insert(
    ggs::grove<gdt::interval, bed_record, std::string>& grove,
    const std::string& filepath,
    bool sorted,
    name_to_key_map* name_map
) {
    gio::bed_reader reader(filepath);

    for (const auto& entry : reader) {
        gdt::interval iv = entry.to_interval();
        bed_record record{entry.chrom, entry.start, entry.end, std::string(reader.extra_fields())};
        gdt::key<gdt::interval, bed_record>* key_ptr = sorted
            ? grove.insert_data(entry.chrom, iv, std::move(record), ggs::sorted)
            : grove.insert_data(entry.chrom, iv, std::move(record));

        if (!name_map) {
            continue;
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
}

} // namespace bed
} // namespace handlers
