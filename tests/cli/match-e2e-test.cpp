/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

// gtest
#include <gtest/gtest.h>

// standard
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "cli_test.hpp"

namespace fs = std::filesystem;

namespace {

// One BED12 line; each block is {start, end}, 0-based half-open.
std::string bed12(const std::string& id, char strand,
                  const std::vector<std::pair<int, int>>& blocks) {
    const int start = blocks.front().first;
    const int end = blocks.back().second;
    std::ostringstream line, sizes, starts;
    for(const auto& [from, to] : blocks) {
        sizes << to - from << ',';
        starts << from - start << ',';
    }
    line << "chr1\t" << start << '\t' << end << '\t' << id << "\t0\t" << strand << '\t' << start
         << '\t' << end << "\t0\t" << blocks.size() << '\t' << sizes.str() << '\t' << starts.str()
         << '\n';
    return line.str();
}

std::string gtf_line(const std::string& type, int start, int end, char strand,
                     const std::string& attributes) {
    return "chr1\tt\t" + type + "\t" + std::to_string(start) + "\t" + std::to_string(end) +
           "\t.\t" + strand + "\t.\t" + attributes + "\n";
}

} // namespace

// T1 has the exons E1 (101-200), E2 (301-400), E3 (801-900). T2 has E1 and E2.
// T3, on the minus strand, has the exons 1101-1200 and 1301-1400.
// A BED block {100, 200} is the exon 101-200.
class CLIMatchE2ETest : public CLIE2ETest {
protected:
    fs::path gtf;
    fs::path index;
    fs::path query;
    fs::path output;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(CLIE2ETest::SetUp());
        gtf = tmp_dir / "test.gtf";
        index = tmp_dir / "test.gg";
        query = tmp_dir / "query.bed";
        output = tmp_dir / "output.tsv";
        const std::string g1 = "gene_id \"G1\";", g2 = "gene_id \"G2\";";
        write_file(gtf,
            gtf_line("gene", 101, 900, '+', g1) +
            gtf_line("transcript", 101, 900, '+', g1 + " transcript_id \"T1\";") +
            gtf_line("exon", 101, 200, '+', g1 + " transcript_id \"T1\";") +
            gtf_line("exon", 301, 400, '+', g1 + " transcript_id \"T1\";") +
            gtf_line("exon", 801, 900, '+', g1 + " transcript_id \"T1\";") +
            gtf_line("transcript", 101, 400, '+', g1 + " transcript_id \"T2\";") +
            gtf_line("exon", 101, 200, '+', g1 + " transcript_id \"T2\";") +
            gtf_line("exon", 301, 400, '+', g1 + " transcript_id \"T2\";") +
            gtf_line("gene", 1101, 1400, '-', g2) +
            gtf_line("transcript", 1101, 1400, '-', g2 + " transcript_id \"T3\";") +
            gtf_line("exon", 1101, 1200, '-', g2 + " transcript_id \"T3\";") +
            gtf_line("exon", 1301, 1400, '-', g2 + " transcript_id \"T3\";"));
        auto idx = run_command(cli(
            "idx -k 3 \"" + gtf.string() + "\" -o \"" + index.string() + "\""
        ));
        ASSERT_EQ(idx.exit_code, 0) << idx.output;
    }

    // The rows of `match` for the query lines; the same from both read modes.
    std::string match(const std::string& query_lines, const std::string& options = "") {
        write_file(query, query_lines);
        const std::string command =
            cli("match \"" + query.string() + "\" -i \"" + index.string() + "\" " + options);
        const auto eager = run_command(command);
        const auto in_place = run_command(command + " --in-place");
        EXPECT_EQ(eager.exit_code, 0) << eager.output;
        EXPECT_EQ(in_place.exit_code, 0) << in_place.output;
        EXPECT_EQ(eager.output, in_place.output);
        return eager.output;
    }
};

TEST_F(CLIMatchE2ETest, FullContainedAndPartial) {
    // All three exons of T1. T2 has only the first two.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {300, 400}, {800, 900}})),
              "r\tT1\tfull\t3/3\nr\tT2\tpartial\t2/3\n");
    // The first two exons: all of T2, a part of T1. One row per chain of the shared exons.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {300, 400}})),
              "r\tT1\tcontained\t2/2\nr\tT2\tfull\t2/2\n");
    // E1 and E3 with E2 skipped: both blocks match T1, but not in order.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {800, 900}})),
              "r\tT1\tpartial\t2/2\nr\tT2\tpartial\t1/2\n");
    // Two query chains in one file: the rows of the first, then of the second.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {300, 400}, {800, 900}}) +
                    bed12("s", '+', {{100, 200}, {300, 400}})),
              "r\tT1\tfull\t3/3\nr\tT2\tpartial\t2/3\n"
              "s\tT1\tcontained\t2/2\ns\tT2\tfull\t2/2\n");
}

TEST_F(CLIMatchE2ETest, OuterEndsAreFreeAndInnerBoundariesAreExact) {
    // The query starts in E1 and ends in E2; the two boundaries at the intron agree.
    EXPECT_EQ(match(bed12("r", '+', {{150, 200}, {300, 350}})),
              "r\tT1\tcontained\t2/2\nr\tT2\tfull\t2/2\n");
    // The first block ends 10 bases before the end of E1.
    EXPECT_EQ(match(bed12("r", '+', {{150, 190}, {300, 350}})),
              "r\tT1\tpartial\t1/2\nr\tT2\tpartial\t1/2\n");
    // A middle block must agree at both ends.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {300, 390}, {800, 900}})),
              "r\tT1\tpartial\t2/3\nr\tT2\tpartial\t1/3\n");
}

TEST_F(CLIMatchE2ETest, ToleranceAllowsABoundaryToDifferByNBases) {
    const std::string both = "r\tT1\tcontained\t2/2\nr\tT2\tfull\t2/2\n";
    const std::string one_of_two = "r\tT1\tpartial\t1/2\nr\tT2\tpartial\t1/2\n";
    // The first block ends 10 bases before the end of E1, inside the exon.
    const std::string inside = bed12("r", '+', {{150, 190}, {300, 350}});
    EXPECT_EQ(match(inside, "--tolerance 9"), one_of_two);
    EXPECT_EQ(match(inside, "--tolerance 10"), both);
    EXPECT_EQ(match(inside, "--tolerance=10"), both);
    // The first block ends 5 bases after the end of E1, outside the exon.
    const std::string outside = bed12("r", '+', {{100, 205}, {300, 400}});
    EXPECT_EQ(match(outside, "--tolerance 4"), one_of_two);
    EXPECT_EQ(match(outside, "--tolerance 5"), both);
    // The second block starts 5 bases after the start of E2.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {305, 400}}), "--tolerance 5"), both);

    write_file(query, inside);
    for (const std::string value : {"-1", "x"}) {
        auto result = run_command(cli("match \"" + query.string() + "\" -i \"" + index.string() +
                                      "\" --tolerance " + value));
        EXPECT_NE(result.exit_code, 0) << value;
        EXPECT_NE(result.output.find("'" + value + "'"), std::string::npos) << result.output;
    }
}

TEST_F(CLIMatchE2ETest, ToleranceDoesNotReplaceTheOverlap) {
    // The second block starts 5 bases after the end of E2: it overlaps no exon.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {405, 450}}), "--tolerance 10"),
              "r\tT1\tpartial\t1/2\nr\tT2\tpartial\t1/2\n");
    // Two blocks in E1, each within 60 bases of its boundaries: both match the
    // same exon, so the chain is not followed.
    EXPECT_EQ(match(bed12("r", '+', {{100, 140}, {160, 200}}), "--tolerance 60"),
              "r\tT1\tpartial\t2/2\nr\tT2\tpartial\t2/2\n");
}

TEST_F(CLIMatchE2ETest, StrictEndsComparesTheOuterEnds) {
    // The query starts in E1 and ends in E2: a match by default, none with the flag.
    EXPECT_EQ(match(bed12("r", '+', {{150, 200}, {300, 350}}), "--strict-ends"), "");
    // One interval: both of its ends are compared.
    EXPECT_EQ(match("chr1\t150\t160\tr\n", "--strict-ends"), "");
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}}), "--strict-ends"),
              "r\tT1\tcontained\t1/1\nr\tT2\tcontained\t1/1\n");
    // The outer ends are the start of E1 and the end of E2.
    EXPECT_EQ(match(bed12("r", '+', {{100, 200}, {300, 400}}), "--strict-ends"),
              "r\tT1\tcontained\t2/2\nr\tT2\tfull\t2/2\n");
    // A query on the middle of T1 (E2, E3): its ends are compared with E2 and E3.
    EXPECT_EQ(match(bed12("r", '+', {{300, 400}, {800, 900}}), "--strict-ends"),
              "r\tT1\tcontained\t2/2\nr\tT2\tpartial\t1/2\n");
    EXPECT_EQ(match(bed12("r", '+', {{320, 400}, {800, 900}}), "--strict-ends"),
              "r\tT1\tpartial\t1/2\n");
}

TEST_F(CLIMatchE2ETest, StrictEndsUsesTheTolerance) {
    // The query starts 20 bases after the start of E2.
    const std::string query_line = bed12("r", '+', {{320, 400}, {800, 900}});
    EXPECT_EQ(match(query_line, "--strict-ends --tolerance 19"), "r\tT1\tpartial\t1/2\n");
    EXPECT_EQ(match(query_line, "--strict-ends --tolerance 20"),
              "r\tT1\tcontained\t2/2\nr\tT2\tpartial\t1/2\n");
}

TEST_F(CLIMatchE2ETest, ABlockOverTwoMembersMatchesNone) {
    // One block from E1 to E3: it covers two introns of T1.
    EXPECT_EQ(match(bed12("r", '+', {{150, 850}})), "");
    // The first block covers E1, the intron and E2; only the block on E3 matches.
    EXPECT_EQ(match(bed12("r", '+', {{100, 400}, {800, 900}})), "r\tT1\tpartial\t1/2\n");
}

TEST_F(CLIMatchE2ETest, BlocksInAnyOrder) {
    // The three exons of T1, with the blocks written right to left.
    EXPECT_EQ(match("chr1\t100\t900\tr\t0\t+\t100\t900\t0\t3\t100,100,100\t700,200,0\n"),
              "r\tT1\tfull\t3/3\nr\tT2\tpartial\t2/3\n");
}

TEST_F(CLIMatchE2ETest, AMalformedQueryLineIsAnError) {
    // blockCount is 3, but the lists have two entries.
    write_file(query, "chr1\t100\t900\tr\t0\t+\t100\t900\t0\t3\t100,100\t0,200\n");
    auto result = run_command(cli("match \"" + query.string() + "\" -i \"" + index.string() + "\""));
    EXPECT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("Block count mismatch"), std::string::npos) << result.output;
}

TEST_F(CLIMatchE2ETest, AChainWithNoStrandIsNotChecked) {
    // A BED4 target has no strand column: a query of any strand is compared.
    const fs::path bed = tmp_dir / "genogrove_match_nostrand.bed";
    const fs::path links = tmp_dir / "genogrove_match_nostrand.tsv";
    write_file(bed, "chr1\t100\t500\ta\nchr1\t600\t900\tb\nchr2\t100\t200\tc\n");
    write_file(links, "c\ta\tfirst:c1\na\tb\tnext:c1\n");
    auto idx = run_command(cli("idx -k 3 \"" + bed.string() + "\" --links \"" + links.string() +
                               "\" -o \"" + index.string() + "\""));
    ASSERT_EQ(idx.exit_code, 0) << idx.output;

    EXPECT_EQ(match(bed12("r", '+', {{100, 500}, {600, 900}})), "r\tc1\tfull\t2/2\n");
    EXPECT_EQ(match(bed12("r", '-', {{100, 500}, {600, 900}})), "r\tc1\tfull\t2/2\n");
}

TEST_F(CLIMatchE2ETest, StrandMustAgreeUnlessTheQueryHasNone) {
    const std::vector<std::pair<int, int>> t3 = {{1100, 1200}, {1300, 1400}};
    EXPECT_EQ(match(bed12("r", '-', t3)), "r\tT3\tfull\t2/2\n");
    EXPECT_EQ(match(bed12("r", '.', t3)), "r\tT3\tfull\t2/2\n");
    EXPECT_EQ(match(bed12("r", '+', t3)), "");
}

TEST_F(CLIMatchE2ETest, NoRowWithoutAMatch) {
    // In the intron between E2 and E3: the query overlaps T1 but no exon.
    EXPECT_EQ(match(bed12("r", '+', {{500, 600}})), "");
    // Over E1, but neither boundary at the intron agrees with a block boundary.
    EXPECT_EQ(match(bed12("r", '+', {{150, 180}, {320, 350}})), "");
}

TEST_F(CLIMatchE2ETest, ALineWithNoBlocksIsOneInterval) {
    // Both ends of a single interval are free, so an overlap is a match.
    EXPECT_EQ(match("chr1\t150\t160\tr\n"), "r\tT1\tcontained\t1/1\nr\tT2\tcontained\t1/1\n");
    EXPECT_EQ(match("chr1\t150\t160\n"), ".\tT1\tcontained\t1/1\n.\tT2\tcontained\t1/1\n");
}

TEST_F(CLIMatchE2ETest, AUserChainOnABedIndex) {
    // target_links.bed: geneA chr1:100-500, geneB chr1:600-900, geneC chr2:200-400.
    // geneC starts the chain c1: geneA, geneB.
    const fs::path data = fs::current_path() / "cli" / "data" / "target_links.bed";
    const fs::path links = tmp_dir / "genogrove_match_links.tsv";
    write_file(links, "geneC\tgeneA\tfirst:c1\ngeneA\tgeneB\tnext:c1\n");
    auto idx = run_command(cli("idx -k 3 \"" + data.string() + "\" --links \"" + links.string() +
                               "\" -o \"" + index.string() + "\""));
    ASSERT_EQ(idx.exit_code, 0) << idx.output;

    EXPECT_EQ(match(bed12("r", '.', {{100, 500}, {600, 900}})), "r\tc1\tfull\t2/2\n");
    EXPECT_EQ(match(bed12("r", '.', {{600, 900}})), "r\tc1\tcontained\t1/1\n");
    // The strand of the chain is that of its first member, geneA (+).
    EXPECT_EQ(match(bed12("r", '+', {{100, 500}, {600, 900}})), "r\tc1\tfull\t2/2\n");
    EXPECT_EQ(match(bed12("r", '-', {{100, 500}, {600, 900}})), "");
}

TEST_F(CLIMatchE2ETest, WritesToAnOutputFile) {
    write_file(query, bed12("r", '+', {{100, 200}, {300, 400}, {800, 900}}));
    auto result = run_command(cli("match -q \"" + query.string() + "\" -i \"" + index.string() +
                                  "\" -o \"" + output.string() + "\""));
    EXPECT_EQ(result.exit_code, 0) << result.output;
    EXPECT_EQ(result.output, "");
    std::stringstream written;
    written << std::ifstream(output).rdbuf();
    EXPECT_EQ(written.str(), "r\tT1\tfull\t3/3\nr\tT2\tpartial\t2/3\n");
}

TEST_F(CLIMatchE2ETest, InputErrors) {
    write_file(query, bed12("r", '+', {{100, 200}}));
    const std::string with_index = " -i \"" + index.string() + "\"";

    auto result = run_command(cli("match \"" + query.string() + "\""));
    EXPECT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("index (-i) is required"), std::string::npos) << result.output;

    result = run_command(cli("match" + with_index));
    EXPECT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("queryfile is required"), std::string::npos) << result.output;

    result = run_command(cli("match /no/such/file.bed" + with_index));
    EXPECT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("does not exist"), std::string::npos) << result.output;

    // The query must be BED: a GTF file has no blocks.
    result = run_command(cli("match \"" + gtf.string() + "\"" + with_index));
    EXPECT_NE(result.exit_code, 0);
    EXPECT_NE(result.output.find("must be BED"), std::string::npos) << result.output;
}
