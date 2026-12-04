/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#include <subcalls/index.hpp>
#include <output_file.hpp>
#include <handlers/bed.hpp>
#include <handlers/gff.hpp>
#include <handlers/links.hpp>

#include <genogrove/io/filetype_detector.hpp>
#include <genogrove/io/gg_format.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace subcalls {

namespace gdt = genogrove::data_type;
namespace ggs = genogrove::structure;
namespace gio = genogrove::io;

namespace {

// Write the format header for `payload_type`, the chromosome names (BED only)
// and the serialised grove, into a temporary file that replaces outputfile
// only once it is complete. A parse
// error never reaches here (the grove is built first), and a failure while
// writing leaves an existing .gg at outputfile untouched. Shared by the BED and
// GFF branches so the open/header/serialize/commit sequence is written once.
template<typename grove_t>
void write_index(grove_t& grove, const std::string& outputfile,
                 gio::gg_payload_type payload_type) {
    atomic_output_file output(outputfile, std::ios::binary);
    gio::gg_header::current(payload_type).write(output.stream());
    if(payload_type == gio::gg_payload_type::BED) {
        handlers::bed::chrom_registry::instance().serialize(output.stream());
    }
    grove.serialize(output.stream());
    output.commit();
}

// The output file: -o, or <inputfile>.gg next to the source file.
std::string output_path(const cxxopts::ParseResult& args) {
    return args.count("outputfile") ? args["outputfile"].as<std::string>()
                                    : args["inputfile"].as<std::string>() + ".gg";
}

} // namespace

cxxopts::Options index::build_options() {
    cxxopts::Options options("genogrove index", "index an interval file");
    options.add_options()
            ("inputfile", "The input file to be indexed",
                    cxxopts::value<std::string>())
            ("o,outputfile", "Write the index to the specified file",
                    cxxopts::value<std::string>())
            ("k,order", "The order of the tree",
                    cxxopts::value<int>()->default_value(std::to_string(DEFAULT_TREE_ORDER)))
            ("s,sorted", "Build the index with less memory, a little slower. The intervals "
                         "of each chromosome in the input file must be sorted by start, "
                         "then end; the order is not checked (BED input; GFF/GTF input is "
                         "always sorted by idx itself)",
                    cxxopts::value<bool>()->default_value("false"))
            ("t,timed", "Measure the time taken for indexing",
                    cxxopts::value<bool>()->default_value("false"))
            ("l,links", "Optional TSV (# comments) of directed edges to add to the index. "
                        "BED input: nameA<TAB>nameB[<TAB>text], names match column 4. "
                        "GFF/GTF input: tagA:tagB<TAB>nameA<TAB>nameB[<TAB>text], each name "
                        "is the value of its tag (gene_id, transcript_id, exon_id, ID, ...) "
                        "on exactly one record.",
                    cxxopts::value<std::string>())
            ("h,help", "Print help")
            ;
    options.parse_positional({"inputfile"});
    options.positional_help("inputfile");

    return options;
}

void index::validate(const cxxopts::ParseResult& args) {
    if(!args.count("inputfile")) {
        throw std::runtime_error("Error: inputfile is required");
    }
    std::string inputfile = args["inputfile"].as<std::string>();
    if(!std::filesystem::exists(inputfile)) {
        throw std::runtime_error("Error: file does not exist: " + inputfile);
    }

    validate_tree_order(args);

    if(args.count("outputfile")) {
        std::filesystem::path outputfile_path(args["outputfile"].as<std::string>());
        auto parent = outputfile_path.parent_path();
        if(!parent.empty() && !std::filesystem::exists(parent)) {
            throw std::runtime_error("Error: parent directory does not exist: " + parent.string());
        }
    }

    if(args.count("links")) {
        const auto links_path = args["links"].as<std::string>();
        if(!std::filesystem::exists(links_path)) {
            throw std::runtime_error("Error: links file does not exist: " + links_path);
        }
    }

    // Committing the output would replace an input with the result. This covers
    // the default output too.
    const std::string outputfile = output_path(args);
    reject_output_alias(outputfile, inputfile, "input file");
    if(args.count("links")) {
        reject_output_alias(outputfile, args["links"].as<std::string>(), "links file");
    }
}

void index::execute(const cxxopts::ParseResult& args) {
    const std::string inputfile = args["inputfile"].as<std::string>();
    const int order = args["k"].as<int>();
    const bool sorted = args["sorted"].as<bool>();
    const bool timed = args["timed"].as<bool>();

    const std::string outputfile = output_path(args);

    // Dispatch on input file type — BED and GFF/GTF are supported. Validate
    // the type before any output side-effect so an unsupported input never
    // truncates an existing .gg at outputfile.
    auto filetype = std::get<0>(gio::filetype_detector::detect_filetype(inputfile));
    if(filetype != gio::filetype::BED &&
       filetype != gio::filetype::GFF &&
       filetype != gio::filetype::GTF) {
        throw std::runtime_error(
            "Error: unsupported input format (only BED, GFF, and GTF are supported)");
    }

    const bool has_links = args.count("links") != 0;

    const auto start_time = std::chrono::steady_clock::now();
    std::size_t edges_added = 0;  // reported after the write when --links was used

    // Build the grove in memory first, then open the output file and write
    // the header + serialised payload. This way a parse error or malformed
    // input row aborts before the output is opened, leaving any pre-existing
    // .gg at outputfile intact.
    if(filetype == gio::filetype::BED) {
        ggs::grove<gdt::interval, handlers::bed::bed_record, std::string> grove(order);

        // Only build the name->key map when --links was requested. Without
        // --links the map is null and grove_insert pays no extra cost.
        handlers::bed::name_to_key_map name_map;
        handlers::bed::grove_insert(
            grove, inputfile, sorted, has_links ? &name_map : nullptr);

        if(has_links) {
            edges_added = handlers::links::apply_to_grove(
                grove, args["links"].as<std::string>(), name_map);
        }

        write_index(grove, outputfile, gio::gg_payload_type::BED);
    } else {  // GFF or GTF (validated above)
        ggs::grove<gdt::interval, gio::gff_entry, std::string> grove(order);

        // -s is not passed on: the builder sorts the indexed keys itself.
        if(sorted) {
            std::cerr << "Note: -s/--sorted has no effect for GFF/GTF input; "
                         "idx sorts the records itself\n";
        }
        const auto keys = handlers::gff::grove_insert(grove, inputfile);
        if(has_links) {
            edges_added =
                handlers::gff::apply_links(grove, args["links"].as<std::string>(), keys);
        }

        write_index(grove, outputfile, gio::gg_payload_type::GFF);
    }

    if(timed) {
        const auto elapsed = std::chrono::steady_clock::now() - start_time;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        std::cout << "Indexed in " << ms << " ms\n";
    }
    std::cout << "Index written to " << outputfile << "\n";
    if(has_links) {
        std::cout << "Added " << edges_added << " graph edges\n";
    }
}

}
