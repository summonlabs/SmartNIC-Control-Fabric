// The command line tool: what it was asked is what it does, or it says no.
// Copyright 2026 Summon Software Labs.
#include <cstdlib>

#include "contract.hpp"

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

namespace {

using namespace contract;

int sncf_tool(const std::string& arguments) {
#if defined(_WIN32)
  const char* const name = "sncf.exe";
  const char* const sink = " > NUL 2>&1";
#else
  const char* const name = "sncf";
  const char* const sink = " > /dev/null 2>&1";
#endif
  const auto program = std::filesystem::path(sncf_test::self_path()).parent_path() / name;
  std::string command = "\"" + program.string() + "\" " + arguments + sink;
#if defined(_WIN32)
  // The command interpreter takes the outer quotes of a line away.
  command = "\"" + command + "\"";
  return std::system(command.c_str());
#else
  const int status = std::system(command.c_str());
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

std::string quoted(const std::filesystem::path& path) { return "\"" + path.string() + "\""; }

SNCF_TEST(an_unusable_command_line_is_a_usage_error) {
  TempDir directory;
  const std::string store = " --store " + quoted(directory.path() / "store");
  SNCF_CHECK_EQ(sncf_tool("verify --stor x"), 1);
  SNCF_CHECK_EQ(sncf_tool("explain --instance 1x" + store), 1);
  // Without workers nothing is ever served, whatever the port becomes.
  SNCF_CHECK_EQ(sncf_tool("serve --port 70000 --workers 0" + store), 1);
  SNCF_CHECK_EQ(sncf_tool("verify --help"), 0);
}

SNCF_TEST(showing_a_store_does_not_create_one) {
  TempDir directory;
  const auto missing = directory.path() / "missing";
  for (const char* command : {"verify", "inspect", "export"}) {
    SNCF_CHECK_EQ(sncf_tool(std::string(command) + " --store " + quoted(missing)), 2);
    SNCF_CHECK(!std::filesystem::exists(missing));
  }
}

SNCF_TEST(the_self_test_can_be_repeated) {
  TempDir directory;
  const std::string store = " --store " + quoted(directory.path() / "store");
  SNCF_CHECK_EQ(sncf_tool("selftest" + store), 0);
  SNCF_CHECK_EQ(sncf_tool("selftest" + store), 0);
  for (const char* command : {"verify", "inspect", "inspect --json", "export", "explain --instance 1"}) {
    SNCF_CHECK_EQ(sncf_tool(command + store), 0);
  }
}

}  // namespace
