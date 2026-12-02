/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#ifndef GENOGROVE_TEST_CLI_TEST_HPP
#define GENOGROVE_TEST_CLI_TEST_HPP

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#ifndef _WIN32
#include <sys/wait.h>
#endif

// GENOGROVE_CLI_PATH is passed as a compile definition from CMake
#ifndef GENOGROVE_CLI_PATH
#error "GENOGROVE_CLI_PATH must be defined"
#endif

struct CmdResult {
    std::string output;
    int exit_code;
};

// Runs a command; the output is stdout and stderr together.
inline CmdResult run_command(const std::string& cmd) {
    CmdResult result;
    const std::string full_cmd = cmd + " 2>&1";
    std::array<char, 4096> buffer;
    // popen/pclose are POSIX; the e2e tests target the Linux/macOS CI matrix.
    FILE* pipe = popen(full_cmd.c_str(), "r");
    if(!pipe) {
        result.exit_code = -1;
        return result;
    }
    while(fgets(buffer.data(), buffer.size(), pipe) != nullptr) {
        result.output += buffer.data();
    }
    const int status = pclose(pipe);
#ifdef _WIN32
    result.exit_code = status;
#else
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    return result;
}

inline void write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream(path) << content;
}

inline std::string read_all(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Each test has its own directory, so tests that run as separate processes at
// the same time (ctest -j) do not read or delete the files of each other.
class TempDirTest : public ::testing::Test {
protected:
    std::filesystem::path tmp_dir;

    void SetUp() override {
        const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
        tmp_dir = std::filesystem::temp_directory_path() /
                  (std::string("genogrove_") + test->test_suite_name() + "_" + test->name());
        std::filesystem::remove_all(tmp_dir);
        std::filesystem::create_directories(tmp_dir);
    }

    void TearDown() override { std::filesystem::remove_all(tmp_dir); }
};

// A test that runs the CLI binary.
class CLIE2ETest : public TempDirTest {
protected:
    std::string cli_path = GENOGROVE_CLI_PATH;

    void SetUp() override {
        TempDirTest::SetUp();
        ASSERT_TRUE(std::filesystem::exists(cli_path)) << "CLI binary not found: " << cli_path;
    }

    // Pass -k 3 when a test builds a tree (idx, isec -t): the fixtures are small,
    // and only a low order makes the tree split.
    std::string cli(const std::string& args) { return "\"" + cli_path + "\" " + args; }
};

#endif // GENOGROVE_TEST_CLI_TEST_HPP
