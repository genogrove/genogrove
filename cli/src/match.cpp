/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#include <subcalls/match.hpp>
#include <output_file.hpp>
#include <handlers/bed.hpp>
#include <handlers/gff.hpp>
#include <handlers/queryable.hpp>

#include <genogrove/io/bed_reader.hpp>
#include <genogrove/io/filetype_detector.hpp>
#include <genogrove/io/gg_format.hpp>
#include <genogrove/structure/grove/grove.hpp>
#include <genogrove/structure/grove/grove_view.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace gdt = genogrove::data_type;
namespace ggs = genogrove::structure;
namespace gio = genogrove::io;

namespace {

using handlers::bed::bed_record;

[[nodiscard]] const std::string& seqid_of(const bed_record& record) { return record.chrom(); }
[[nodiscard]] const std::string& seqid_of(const gio::gff_entry& record) { return record.seqid; }
[[nodiscard]] std::optional<char> strand_of(const bed_record& record) { return record.strand(); }
[[nodiscard]] std::optional<char> strand_of(const gio::gff_entry& record) { return record.strand; }

// One line of the query file: an ordered chain of intervals.
struct query_chain {
    std::string id;
    std::string seqid;
    std::optional<char> strand;
    std::vector<gdt::interval> blocks; // ascending
};

// The blocks of a BED12 line; a line with no blocks is a chain of one interval.
// A block of size 0 is left out. The format does not fix the order of the
// blocks, so they are sorted.
[[nodiscard]] query_chain to_chain(const gio::bed_entry& entry) {
    query_chain chain{entry.name.value_or("."), entry.chrom, entry.strand, {}};
    if (!entry.blocks) {
        chain.blocks.push_back(entry.to_interval());
        return chain;
    }
    for (std::size_t i = 0; i < entry.blocks->sizes.size(); ++i) {
        const std::size_t start = entry.start + entry.blocks->starts[i];
        if (entry.blocks->sizes[i] > 0) {
            chain.blocks.emplace_back(start, start + entry.blocks->sizes[i] - 1);
        }
    }
    std::sort(chain.blocks.begin(), chain.blocks.end());
    return chain;
}

// Every member of the chain, found from one of them: back over the `next`
// edges of the chain to its first member, then forward to its last. Returned
// in ascending order (a chain on the minus strand runs right to left). A loop
// in a links file ends the walk.
template <handlers::interval_queryable grove_t, typename key_ptr>
[[nodiscard]] std::vector<key_ptr> chain_members(grove_t& grove, key_ptr member,
                                                 std::string_view chain_id) {
    const auto continues = [chain_id](const std::string& text) {
        return handlers::gff::continues_chain(text, chain_id);
    };
    std::unordered_set<const void*> seen{member};
    std::vector<key_ptr> members;
    for (auto before = grove.get_in_neighbors_if(member, continues);
         !before.empty() && seen.insert(before.front()).second;
         before = grove.get_in_neighbors_if(before.front(), continues)) {
        members.push_back(before.front());
    }
    std::ranges::reverse(members);
    members.push_back(member);
    for (auto after = grove.get_neighbors_if(member, continues);
         !after.empty() && seen.insert(after.front()).second;
         after = grove.get_neighbors_if(after.front(), continues)) {
        members.push_back(after.front());
    }
    if (members.front()->get_value() > members.back()->get_value()) {
        std::ranges::reverse(members);
    }
    return members;
}

struct match_rule {
    std::size_t tolerance = 0; // bases a boundary may differ by (--tolerance)
    bool strict_ends = false;  // compare the two outer ends of the query too (--strict-ends)
};

// The index of the member that the block matches: the only member that the
// block overlaps, with a start and an end within the tolerance. A free
// boundary is not compared.
template <typename key_ptr>
[[nodiscard]] std::optional<std::size_t> matching_member(const std::vector<key_ptr>& members,
                                                         const query_chain& query,
                                                         std::size_t block,
                                                         const match_rule& rule) {
    const gdt::interval& wanted = query.blocks[block];
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (seqid_of(members[i]->get_data()) != query.seqid ||
            !gdt::interval::overlaps(members[i]->get_value(), wanted)) {
            continue;
        }
        if (found) {
            return std::nullopt; // over two members: it covers the gap between them
        }
        found = i;
    }
    if (!found) {
        return std::nullopt;
    }
    const gdt::interval& member = members[*found]->get_value();
    // Without --strict-ends the outer ends of the query are free: a read can
    // start and end inside an exon.
    const bool free_start = !rule.strict_ends && block == 0;
    const bool free_end = !rule.strict_ends && block + 1 == query.blocks.size();
    const auto within_tolerance = [&rule](std::size_t a, std::size_t b) {
        return (a > b ? a - b : b - a) <= rule.tolerance;
    };
    const bool same = (free_start || within_tolerance(member.get_start(), wanted.get_start())) &&
                      (free_end || within_tolerance(member.get_end(), wanted.get_end()));
    return same ? found : std::nullopt;
}

// Print the row of one query chain and one target chain:
//   <query id> <TAB> <target id> <TAB> <class> <TAB> <matched>/<total>
// No row when no block matches, or when both have a strand and the two differ.
template <typename key_ptr>
void report(const query_chain& query, std::string_view chain_id,
            const std::vector<key_ptr>& members, const match_rule& rule,
            subcalls::row_writer& rows) {
    const auto stranded = [](std::optional<char> strand) { return strand == '+' || strand == '-'; };
    const std::optional<char> strand = strand_of(members.front()->get_data());
    if (stranded(query.strand) && stranded(strand) && query.strand != strand) {
        return;
    }
    std::size_t matched = 0;
    bool in_order = true; // each block matches the member after the one before it
    std::optional<std::size_t> previous;
    for (std::size_t block = 0; block < query.blocks.size(); ++block) {
        const auto member = matching_member(members, query, block, rule);
        if (!member) {
            in_order = false;
            continue;
        }
        ++matched;
        if (previous && *member != *previous + 1) {
            in_order = false;
        }
        previous = member;
    }
    if (matched == 0) {
        return;
    }
    std::string_view match_class = "partial";
    if (in_order) {
        match_class = query.blocks.size() == members.size() ? "full" : "contained";
    }
    std::string& row = rows.row();
    row += query.id;
    row += '\t';
    row += chain_id;
    row += '\t';
    row += match_class;
    row += '\t';
    row += std::to_string(matched);
    row += '/';
    row += std::to_string(query.blocks.size());
    rows.end_row();
}

// Compare one query chain with every stored chain that has a member under one
// of its blocks. Each chain is compared once.
template <handlers::interval_queryable grove_t>
void match_chain(grove_t& grove, const query_chain& query, const match_rule& rule,
                 subcalls::row_writer& rows) {
    std::unordered_set<std::string> compared;
    for (const gdt::interval& block : query.blocks) {
        // Bound to a local: get_keys() returns a reference into the result.
        auto result = grove.intersect(block, query.seqid);
        for (auto* hit : result.get_keys()) {
            for (const std::string& text : grove.get_in_edges(hit)) {
                handlers::gff::for_each_chain_id(text, [&](std::string_view chain_id) {
                    if (compared.emplace(chain_id).second) {
                        report(query, chain_id, chain_members(grove, hit, chain_id), rule, rows);
                    }
                });
            }
        }
    }
}

template <handlers::interval_queryable grove_t>
void run_match(grove_t& grove, const std::string& queryfile, const match_rule& rule,
               std::ostream& out) {
    gio::bed_reader reader(queryfile);
    subcalls::row_writer rows(out);
    for (const auto& entry : reader) {
        match_chain(grove, to_chain(entry), rule, rows);
    }
    if (const std::string error = reader.get_error_message(); !error.empty()) {
        throw std::runtime_error("Error: " + queryfile + ": " + error);
    }
}

template <typename payload_t>
void match_index(const std::string& index_path, std::ifstream& in, bool in_place,
                 const std::string& queryfile, const match_rule& rule, std::ostream& out) {
    if (in_place) {
        auto grove = ggs::grove_view<gdt::interval, payload_t, std::string>::open(
            index_path, static_cast<std::streamoff>(in.tellg()));
        run_match(grove, queryfile, rule, out);
    } else {
        auto grove = ggs::grove<gdt::interval, payload_t, std::string>::deserialize(in);
        run_match(grove, queryfile, rule, out);
    }
}

} // namespace

namespace subcalls {

cxxopts::Options match::build_options() {
    cxxopts::Options options("match", "Compare chains of intervals with the chains in the index");
    options.add_options()
            ("q,queryfile", "The query chains: a BED12 file, one chain per line (its blocks)",
             cxxopts::value<std::string>())
            ("i,indexfile", "A prebuilt .gg index with chains (a GFF/GTF index, or an "
                            "index with 'first:<id>' / 'next:<id>' links)",
             cxxopts::value<std::string>())
            ("in-place", "Read only the blocks of the index that a query touches "
                         "instead of loading the whole file into memory")
            ("tolerance", "A boundary of a query interval matches when it differs from "
                          "the boundary of the chain member by at most N bases. The "
                          "interval must still overlap exactly one member of the chain",
             cxxopts::value<std::size_t>()->default_value("0"), "N")
            ("strict-ends", "Compare also the start of the first query interval and the "
                            "end of the last one (by default these two are not compared: "
                            "an overlap with the member is enough)")
            ("o,outputfile", "Write the result rows to the specified file",
             cxxopts::value<std::string>()->default_value("stdout"))
            ("h,help", "Print the help")
            ;
    options.parse_positional({"queryfile"});
    return options;
}

void match::validate(const cxxopts::ParseResult& args) {
    if(!args.count("queryfile")) {
        throw std::runtime_error("Error: queryfile is required");
    }
    if(!args.count("indexfile")) {
        throw std::runtime_error("Error: a prebuilt index (-i) is required");
    }
    const std::string queryfile = args["queryfile"].as<std::string>();
    const std::string indexfile = args["indexfile"].as<std::string>();
    for(const std::string& file : {queryfile, indexfile}) {
        if(!std::filesystem::exists(file)) {
            throw std::runtime_error("Error: file does not exist: " + file);
        }
    }
    if(std::get<0>(gio::filetype_detector::detect_filetype(queryfile)) != gio::filetype::BED) {
        throw std::runtime_error("Error: query file must be BED (BED12, one chain per line)");
    }
    const std::string outputfile = args["outputfile"].as<std::string>();
    if(outputfile != "stdout") {
        const auto parent = std::filesystem::path(outputfile).parent_path();
        if(!parent.empty() && !std::filesystem::exists(parent)) {
            throw std::runtime_error("Error: parent directory does not exist: " + parent.string());
        }
        // Committing the output would replace an input with the result.
        reject_output_alias(outputfile, queryfile, "query file");
        reject_output_alias(outputfile, indexfile, "index file");
    }
}

void match::execute(const cxxopts::ParseResult& args) {
    const std::string queryfile = args["queryfile"].as<std::string>();
    const std::string index_path = args["indexfile"].as<std::string>();
    const std::string outputfile = args["outputfile"].as<std::string>();
    const bool in_place = args["in-place"].as<bool>();
    const match_rule rule{.tolerance = args["tolerance"].as<std::size_t>(),
                          .strict_ends = args["strict-ends"].as<bool>()};

    // A file is written beside its destination and moved over it by commit(),
    // so a failure never leaves a half-written output.
    std::unique_ptr<atomic_output_file> output_file;
    std::ostream* out = &std::cout;
    if(outputfile != "stdout") {
        output_file = std::make_unique<atomic_output_file>(outputfile);
        out = &output_file->stream();
    }

    std::ifstream in(index_path, std::ios::binary);
    if(!in) {
        throw std::runtime_error("Error: could not open index file: " + index_path);
    }
    const auto header = gio::gg_header::read(in);
    if(header.payload_type == gio::gg_payload_type::BED) {
        (void)handlers::bed::chrom_registry::deserialize(in);
        match_index<bed_record>(index_path, in, in_place, queryfile, rule, *out);
    } else { // GFF: gg_header::read() rejects any other value
        match_index<gio::gff_entry>(index_path, in, in_place, queryfile, rule, *out);
    }

    if(output_file) {
        output_file->commit();
    }
}

} // namespace subcalls
