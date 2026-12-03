/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#include <subcalls/intersect.hpp>
#include <output_file.hpp>
#include <handlers/bed.hpp>
#include <handlers/gff.hpp>
#include <handlers/vcf.hpp>

#include <genogrove/io/filetype_detector.hpp>
#include <genogrove/io/gg_format.hpp>
#include <genogrove/structure/grove/grove_view.hpp>
#include <handlers/queryable.hpp>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gdt = genogrove::data_type;
namespace ggs = genogrove::structure;
namespace gio = genogrove::io;

namespace {

bool is_gff_or_gtf(gio::filetype t) {
    return t == gio::filetype::GFF || t == gio::filetype::GTF;
}

// The print callbacks get the key; a GFF row needs the payload only.
void print_gff_key(std::string& row, const gdt::key<gdt::interval, gio::gff_entry>& key) {
    handlers::gff::print_gff_result(row, key.get_data());
}

// Which graph edges --hops follows from each overlapping interval.
enum class direction { out, in, both };

// What a row is: an overlap (pairs), an overlap with its chains (--chain), a
// query with a hit (--unique), a query with no hit (--invert), or a query with
// its number of hits (--count).
enum class row_mode { pairs, chain, unique, invert, count };

// --hops value: 0 = off (default), N = follow up to N edges, "all" = whole
// connected component.
constexpr std::size_t HOPS_ALL = std::numeric_limits<std::size_t>::max();

[[nodiscard]] std::size_t parse_hops(const std::string& s) {
    if (s == "all") {
        return HOPS_ALL;
    }
    std::size_t v = 0;
    const auto* end = s.data() + s.size();
    auto [p, ec] = std::from_chars(s.data(), end, v);
    if (ec != std::errc{} || p != end) {
        throw std::runtime_error(
            "Error: --hops must be a non-negative integer or 'all', got '" + s + "'");
    }
    return v;
}

[[nodiscard]] direction parse_direction(const std::string& s) {
    if (s == "out") return direction::out;
    if (s == "in") return direction::in;
    if (s == "both") return direction::both;
    throw std::runtime_error(
        "Error: --direction must be one of out, in, both, got '" + s + "'");
}

// Throws on options that are not allowed together: --hops and --chain report
// intervals of the index; --unique, --invert and --count report queries.
[[nodiscard]] row_mode parse_row_mode(const cxxopts::ParseResult& args) {
    const bool hops = parse_hops(args["hops"].as<std::string>()) > 0;
    const bool chain = args["chain"].as<bool>();
    const bool unique = args["unique"].as<bool>();
    const bool invert = args["invert"].as<bool>();
    const bool count = args["count"].as<bool>();
    if (hops && chain) {
        throw std::runtime_error("Error: --chain and --hops are not supported together yet");
    }
    if (unique + invert + count > 1) {
        throw std::runtime_error("Error: only one of --unique, --invert and --count is allowed");
    }
    if ((unique || invert || count) && (hops || chain)) {
        throw std::runtime_error(
            std::string("Error: --") + (unique ? "unique" : invert ? "invert" : "count") +
            " is not allowed with --hops or --chain");
    }
    return chain ? row_mode::chain
           : unique ? row_mode::unique
           : invert ? row_mode::invert
           : count ? row_mode::count
                   : row_mode::pairs;
}

template <typename key_ptr>
constexpr bool has_gff_payload =
    std::is_same_v<std::remove_cvref_t<decltype(std::declval<key_ptr>()->get_data())>,
                   gio::gff_entry>;

// One interval reached by following edges from a seed (an overlap hit).
template <typename key_ptr>
struct reached_key {
    std::size_t seed;  // index into the seeds vector it was first reached from
    key_ptr key;
    std::size_t hops;
};

// Multi-source BFS from all seeds of one query. It follows the graph edges
// between keys, of any edge text: the links of `idx --links` and, in a GFF
// index, the edges of the gene model. (The pointers between the nodes of the
// B+ tree are not graph edges.) FIFO order means the first time a key is seen
// is also its minimum hop count, and among equal distances the earlier seed
// wins — so each key is reported once, with min hops, under one seed. Seeds
// themselves are hop 0 and never reported as reached.
template <handlers::interval_queryable grove_t, typename key_ptr>
[[nodiscard]] std::vector<reached_key<key_ptr>> walk_edges(
    grove_t& grove, const std::vector<key_ptr>& seeds, std::size_t max_hops,
    direction dir) {
    struct item { key_ptr key; std::size_t seed; std::size_t hops; };
    std::unordered_set<const void*> seen(seeds.begin(), seeds.end());
    std::deque<item> frontier;
    for (std::size_t i = 0; i < seeds.size(); ++i) {
        frontier.push_back({seeds[i], i, 0});
    }
    std::vector<reached_key<key_ptr>> out;
    while (!frontier.empty()) {
        const item cur = frontier.front();
        frontier.pop_front();
        if (cur.hops == max_hops) {
            continue;
        }
        auto visit = [&](key_ptr next) {
            if (seen.insert(next).second) {
                out.push_back({cur.seed, next, cur.hops + 1});
                frontier.push_back({next, cur.seed, cur.hops + 1});
            }
        };
        if (dir != direction::in) {
            for (auto* n : grove.get_neighbors(cur.key)) visit(n);
        }
        if (dir != direction::out) {
            for (auto* n : grove.get_in_neighbors(cur.key)) visit(n);
        }
    }
    // Group by seed so each seed's reached rows follow its own overlap row;
    // stable keeps the hop order within a seed.
    std::stable_sort(out.begin(), out.end(),
                     [](const auto& a, const auto& b) { return a.seed < b.seed; });
    return out;
}

// One chain: the target of a `first:<id>` edge, then the targets of the
// `next` edges that list the id, in order.
template <typename key_ptr>
struct chain_block {
    std::string id;
    std::vector<key_ptr> members;
};

// The chains that start at `owner`, one per `first:<id>` edge. A chain ends
// where no `next` edge lists its id, or at a member it already has (a loop in
// a links file). At a fork the first edge is taken.
template <handlers::interval_queryable grove_t, typename key_ptr>
[[nodiscard]] std::vector<chain_block<key_ptr>> chains_from(grove_t& grove, key_ptr owner) {
    using handlers::gff::edge_first_prefix;
    std::vector<chain_block<key_ptr>> chains;
    for (const std::string& first : grove.get_edges(owner)) {
        const auto same_id = [&first](const auto& chain) {
            return first.compare(edge_first_prefix.size(), std::string::npos, chain.id) == 0;
        };
        if (!first.starts_with(edge_first_prefix) || std::ranges::any_of(chains, same_id)) {
            continue;
        }
        chain_block<key_ptr> chain{first.substr(edge_first_prefix.size()), {}};
        const auto continues = [&chain](const std::string& text) {
            return handlers::gff::continues_chain(text, chain.id);
        };
        // Only the edges of the chain are resolved: in a grove_view each
        // resolved target can be a block read.
        std::unordered_set<const void*> seen;
        auto next = grove.get_neighbors_if(
            owner, [&first](const std::string& text) { return text == first; });
        while (!next.empty() && seen.insert(next.front()).second) {
            chain.members.push_back(next.front());
            next = grove.get_neighbors_if(next.front(), continues);
        }
        chains.push_back(std::move(chain));
    }
    return chains;
}

// --chain: each hit, then every member of each chain that starts at it:
//   <member row> <TAB> <chain id> <TAB> <number>      (1 = first member)
// A hit that is a member of such a chain has no row of its own, unless it
// starts a chain itself: a chain always comes after the row it starts at.
template <handlers::interval_queryable grove_t, typename key_ptr, typename print_fn>
void print_with_chains(grove_t& grove, const std::vector<key_ptr>& hits,
                       subcalls::row_writer& rows, print_fn print) {
    std::vector<std::vector<chain_block<key_ptr>>> chains;
    std::unordered_set<const void*> in_chain;
    for (key_ptr hit : hits) {
        chains.push_back(chains_from(grove, hit));
        for (const auto& chain : chains.back()) {
            in_chain.insert(chain.members.begin(), chain.members.end());
        }
    }
    for (std::size_t i = 0; i < hits.size(); ++i) {
        if (chains[i].empty() && in_chain.contains(hits[i])) {
            continue;
        }
        std::string& row = rows.row();
        print(row, *hits[i]);
        rows.end_row();
        for (const auto& chain : chains[i]) {
            for (std::size_t n = 0; n < chain.members.size(); ++n) {
                print(row, *chain.members[n]);
                row += '\t';
                row += chain.id;
                row += '\t';
                row += std::to_string(n + 1);
                rows.end_row();
            }
        }
    }
}

// Run a query file against a populated grove/grove_view and print each hit.
// Query iteration is chosen by the query file type; the printer is chosen by
// the target's payload type. Decoupling the two is what makes cross-type
// queries (e.g. a BED query against a GFF index) work — grove::intersect only
// consumes (interval, index), and both readers emit intervals in the same
// canonical 0-based-inclusive space (see iterate_query).
//
// In a GFF index, a hit that is a member of a chain (an exon) is printed
// after each hit that owns the chain (its transcripts); see group_by_chain.
//
// With max_hops > 0, each overlap row is followed by one row per interval
// reached over the graph edges between keys (see walk_edges):
//   <query chrom> <start> <end> <TAB> <seed row> <TAB> <reached row> <TAB> <hops>
// The query columns are 0-based half-open like the BED-style payload rows.
//
// With row_mode::chain, the output is that of print_with_chains. With
// row_mode::unique, each query that has a hit is one row (its chrom, start,
// end); with row_mode::invert, each query that has no hit; with
// row_mode::count, each query with its number of hits as column 4. The hits
// are not printed in these three modes.
template <handlers::interval_queryable grove_t, typename print_fn>
void run_intersect(grove_t& grove, const std::string& queryfile,
                   gio::filetype query_type, std::ostream& out, print_fn print,
                   row_mode mode, std::size_t max_hops = 0,
                   direction dir = direction::both) {
    subcalls::row_writer rows(out);
    auto handle = [&](gdt::interval iv, const std::string& index) {
        const auto append_query = [&](std::string& row) {
            row += index;
            row += '\t';
            row += std::to_string(iv.get_start());
            row += '\t';
            row += std::to_string(iv.get_end() + 1);
        };
        if (mode == row_mode::unique || mode == row_mode::invert) {
            if (grove.overlaps_any(iv, index) == (mode == row_mode::unique)) {
                append_query(rows.row());
                rows.end_row();
            }
            return;
        }
        // Bind the query_result to a local: get_keys() returns a reference into
        // it, so iterating grove.intersect(...).get_keys() directly would dangle
        // once the temporary is destroyed at the end of the range expression.
        auto results = grove.intersect(iv, index);
        const auto& hits = results.get_keys();
        if (mode == row_mode::count) {
            std::string& row = rows.row();
            append_query(row);
            row += '\t';
            row += std::to_string(hits.size());
            rows.end_row();
            return;
        }
        if (mode == row_mode::chain) {
            print_with_chains(grove, hits, rows, print);
            return;
        }
        using key_ptr = typename std::remove_cvref_t<decltype(hits)>::value_type;
        std::vector<key_ptr> grouped;
        if constexpr (has_gff_payload<key_ptr>) {
            grouped = handlers::gff::group_by_chain(grove, hits);
        }
        const auto& keys = has_gff_payload<key_ptr> ? grouped : hits;
        std::string& row = rows.row();
        if (max_hops == 0) {
            for (auto* key : keys) {
                print(row, *key);
                rows.end_row();
            }
            return;
        }
        const auto reached = walk_edges(grove, keys, max_hops, dir);
        auto r = reached.begin();
        for (std::size_t i = 0; i < keys.size(); ++i) {
            print(row, *keys[i]);
            rows.end_row();
            for (; r != reached.end() && r->seed == i; ++r) {
                append_query(row);
                row += '\t';
                print(row, *keys[i]);
                row += '\t';
                print(row, *r->key);
                row += '\t';
                row += std::to_string(r->hops);
                rows.end_row();
            }
        }
    };
    if (query_type == gio::filetype::BED) {
        handlers::bed::iterate_query(queryfile, handle);
    } else if (query_type == gio::filetype::VCF) {
        handlers::vcf::iterate_query(queryfile, handle);
    } else {  // GFF / GTF (validated before dispatch)
        handlers::gff::iterate_query(queryfile, handle);
    }
}

// Query a prebuilt .gg index of payload type `payload_t`, choosing between an
// in-place grove_view (read only the blocks each query touches) and a fully
// deserialized in-memory grove. Written once here so the eager/in-place split
// is not duplicated per payload type at the call site.
template <typename payload_t, typename print_fn>
void query_index(const std::string& index_path, std::ifstream& in, bool in_place,
                 std::streamoff data_offset, const std::string& queryfile,
                 gio::filetype query_filetype, std::ostream& out, print_fn print,
                 row_mode mode, std::size_t max_hops, direction dir) {
    if(in_place) {
        // grove_view only knows the edges of blocks it has paged in, and the
        // .gg directory carries no edge total, so an index built without
        // --links cannot be detected here without reading every block. It
        // walks an empty graph instead of failing up front like the eager
        // path; say so once on stderr so empty traversals are not a surprise.
        // No warning for a GFF index: it has the edges of its gene model, and
        // one from a file with no gene or transcript line is silent here.
        if(max_hops > 0 && !std::is_same_v<payload_t, gio::gff_entry>) {
            std::cerr << "Warning: --in-place cannot verify that " << index_path
                      << " was built with 'idx --links'; a link-less index yields "
                         "no reached rows\n";
        }
        auto grove = ggs::grove_view<gdt::interval, payload_t, std::string>::open(
            index_path, data_offset);
        run_intersect(grove, queryfile, query_filetype, out, print, mode, max_hops, dir);
    } else {
        auto grove = ggs::grove<gdt::interval, payload_t, std::string>::deserialize(in);
        // A BED index built without --links, or a GFF index from a file with
        // no gene or transcript line and no links.
        if(max_hops > 0 && grove.edge_count() == 0) {
            throw std::runtime_error(
                "Error: --hops has no edge to follow in " + index_path +
                " (build the index with 'idx --links', or from a GFF/GTF file "
                "with gene and transcript lines)");
        }
        run_intersect(grove, queryfile, query_filetype, out, print, mode, max_hops, dir);
    }
}

} // namespace

namespace subcalls {

cxxopts::Options intersect::build_options() {
    cxxopts::Options options("intersect", "Search for interval overlaps in the index");
    options.add_options()
            ("q,queryfile", "The query file to search for overlaps (BED, GFF/GTF, or VCF)",
             cxxopts::value<std::string>())
            ("t,targetfile", "The target file to build the grove from (BED or GFF/GTF)",
                    cxxopts::value<std::string>())
            ("i,indexfile", "A prebuilt .gg index to search against",
                    cxxopts::value<std::string>())
            ("in-place", "Query the prebuilt index (-i) in place: read only the "
                         "blocks each query touches instead of loading the whole "
                         "file into memory (requires -i)")
            ("o,outputfile", "Write the intersection results to the specified file",
             cxxopts::value<std::string>()->default_value("stdout"))
            ("k,order", "The order of the tree built from -t (not allowed with -i)",
             cxxopts::value<int>()->default_value(std::to_string(DEFAULT_TREE_ORDER)))
            ("hops", "Follow the graph edges between intervals (the links of "
                     "idx --links, and the gene model of a GFF/GTF index) from each "
                     "overlapping interval up to N hops, or 'all' for the whole "
                     "connected component, and report each reached interval once "
                     "with its minimum hop count (requires -i; 0 = off)",
             cxxopts::value<std::string>()->default_value("0"))
            ("direction", "Which edges --hops follows: out, in, or both",
             cxxopts::value<std::string>()->default_value("both"))
            ("chain", "After each overlapping interval that starts a chain (a "
                      "transcript of a GFF/GTF index; a 'first:<id>' link), print "
                      "every member of the chain in order, with the chain id and "
                      "the number of the member (not allowed with --hops)")
            ("u,unique", "Print each query that overlaps an interval one time "
                         "(chrom, start, end; 0-based, half-open), not one row for "
                         "each overlap (not allowed with --invert, --count, --hops "
                         "or --chain)")
            ("invert", "Print each query that overlaps no interval (chrom, start, "
                       "end; 0-based, half-open); the opposite of --unique (not "
                       "allowed with --unique, --count, --hops or --chain)")
            ("c,count", "Print each query one time with the number of intervals "
                        "that it overlaps (chrom, start, end, count; 0-based, "
                        "half-open); 0 if it overlaps none. In a GFF/GTF index each "
                        "gene, transcript and exon is one interval, and an exon "
                        "that transcripts share counts one time; the default "
                        "output prints it one time for each transcript (not "
                        "allowed with --unique, --invert, --hops or --chain)")
            ("h,help", "Print the help")
            ;
    options.parse_positional({"queryfile", "targetfile"});
    return options;
}

void intersect::validate(const cxxopts::ParseResult& args) {
    if(!args.count("queryfile")) {
        throw std::runtime_error("Error: queryfile is required");
    }
    auto queryfile = args["queryfile"].as<std::string>();
    if(!std::filesystem::exists(queryfile)) {
        throw std::runtime_error("Error: file does not exist: " + queryfile);
    }

    const bool has_target = args.count("targetfile") != 0;
    const bool has_index = args.count("indexfile") != 0;
    if(!has_target && !has_index) {
        throw std::runtime_error(
            "Error: a target file (-t) or a prebuilt index (-i) is required");
    }
    // Both at once would leave one unused. The index used to win silently, so
    // a stale -i next to a fresh -t queried the wrong data without a word;
    // reject the pair instead of picking one.
    if(has_target && has_index) {
        throw std::runtime_error(
            "Error: -t and -i are mutually exclusive; pass a target to build from "
            "or a prebuilt index to query");
    }
    if(has_target) {
        auto targetfile = args["targetfile"].as<std::string>();
        if(!std::filesystem::exists(targetfile)) {
            throw std::runtime_error("Error: file does not exist: " + targetfile);
        }
    }
    if(has_index) {
        auto indexfile = args["indexfile"].as<std::string>();
        if(!std::filesystem::exists(indexfile)) {
            throw std::runtime_error("Error: file does not exist: " + indexfile);
        }
    }

    // --in-place reads a prebuilt index on demand; a target (-t) is built in
    // memory, so it has no on-disk index to read in place.
    if(args.count("in-place") && !has_index) {
        throw std::runtime_error(
            "Error: --in-place requires a prebuilt index (-i)");
    }

    if(args.count("outputfile")) {
        std::string outputfile = args["outputfile"].as<std::string>();
        if(outputfile != "stdout") {
            std::filesystem::path outputfile_path(outputfile);
            auto parent = outputfile_path.parent_path();
            if(!parent.empty() && !std::filesystem::exists(parent)) {
                throw std::runtime_error("Error: parent directory does not exist: " + parent.string());
            }

            // Committing the output would replace an input with the result.
            reject_output_alias(outputfile, queryfile, "query file");
            if(has_target) {
                reject_output_alias(outputfile, args["targetfile"].as<std::string>(),
                                    "target file");
            }
            if(has_index) {
                reject_output_alias(outputfile, args["indexfile"].as<std::string>(),
                                    "index file");
            }
        }
    }

    validate_tree_order(args);
    // The order is only consumed when a target (-t) is built in memory. A
    // prebuilt index carries its own order, so -k with -i would be silently
    // ignored; reject it rather than let a user believe it took effect.
    // count() only sees flags given on the command line, not the default.
    if(args.count("order") && has_index) {
        throw std::runtime_error(
            "Error: -k/--order only applies when building from a target (-t); "
            "a prebuilt index (-i) keeps the order it was built with");
    }

    // --hops is for a prebuilt index (-i) only.
    const bool hops = parse_hops(args["hops"].as<std::string>()) > 0;
    if(hops && !has_index) {
        throw std::runtime_error("Error: --hops requires a prebuilt index (-i)");
    }
    // Called for their throw on an invalid value; execute() parses them again.
    static_cast<void>(parse_row_mode(args));
    static_cast<void>(parse_direction(args["direction"].as<std::string>()));
}

void intersect::execute(const cxxopts::ParseResult& args) {
    const std::string queryfile = args["queryfile"].as<std::string>();
    const int k = args["k"].as<int>();
    const row_mode mode = parse_row_mode(args);

    // Output stream: either stdout (default) or a user-specified file. A file is
    // written beside its destination and only moved over it by commit() at the
    // end, so a failure never leaves a truncated or half-written output.
    std::unique_ptr<atomic_output_file> output_file;
    std::ostream* outputStream = &std::cout;
    if(args.count("outputfile")) {
        const std::string outputfile = args["outputfile"].as<std::string>();
        if(outputfile != "stdout") {
            output_file = std::make_unique<atomic_output_file>(outputfile);
            outputStream = &output_file->stream();
        }
    }

    // The query type only selects how query records are iterated; the output
    // format follows the target/index payload type. So query and target types
    // are independent — a BED query may run against a GFF index and vice versa.
    // The query must still be a supported interval format.
    auto query_filetype = std::get<0>(gio::filetype_detector::detect_filetype(queryfile));
    if(query_filetype != gio::filetype::BED && query_filetype != gio::filetype::VCF
       && !is_gff_or_gtf(query_filetype)) {
        throw std::runtime_error(
            "Error: query file must be BED, GFF, GTF, or VCF");
    }

    // validate() guarantees at least one of -i / -t is present; when both are
    // given, the explicit index wins.
    if(args.count("indexfile")) {
        const std::string index_path = args["indexfile"].as<std::string>();
        std::ifstream in(index_path, std::ios::binary);
        if(!in) {
            throw std::runtime_error("Error: could not open index file: " + index_path);
        }
        const auto header = gio::gg_header::read(in);
        if(header.payload_type == gio::gg_payload_type::BED) {
            (void)handlers::bed::chrom_registry::deserialize(in);
        }
        // --in-place queries the file on disk via grove_view instead of loading
        // it all; the grove stream begins after the header and the registry.
        const bool in_place = args.count("in-place") != 0;
        const auto data_offset = static_cast<std::streamoff>(in.tellg());
        const auto max_hops = parse_hops(args["hops"].as<std::string>());
        const auto dir = parse_direction(args["direction"].as<std::string>());

        if(header.payload_type == gio::gg_payload_type::BED) {
            query_index<handlers::bed::bed_record>(
                index_path, in, in_place, data_offset, queryfile, query_filetype, *outputStream,
                handlers::bed::print_bed_result, mode, max_hops, dir);
        } else {  // GFF — gg_header::read() rejects any other value
            query_index<gio::gff_entry>(index_path, in, in_place, data_offset,
                                        queryfile, query_filetype, *outputStream,
                                        print_gff_key, mode, max_hops, dir);
        }
    } else {
        const std::string targetfile = args["targetfile"].as<std::string>();
        auto target_filetype =
            std::get<0>(gio::filetype_detector::detect_filetype(targetfile));

        if(target_filetype == gio::filetype::BED) {
            ggs::grove<gdt::interval, handlers::bed::bed_record, std::string> grove(k);
            handlers::bed::grove_insert(grove, targetfile);
            run_intersect(grove, queryfile, query_filetype, *outputStream,
                          handlers::bed::print_bed_result, mode);
        } else if(is_gff_or_gtf(target_filetype)) {
            ggs::grove<gdt::interval, gio::gff_entry, std::string> grove(k);
            handlers::gff::grove_insert(grove, targetfile);
            run_intersect(grove, queryfile, query_filetype, *outputStream,
                          print_gff_key, mode);
        } else {
            throw std::runtime_error(
                "Error: unsupported target format (only BED, GFF, and GTF are supported)");
        }
    }

    if(output_file) {
        output_file->commit();
    }
}

}
