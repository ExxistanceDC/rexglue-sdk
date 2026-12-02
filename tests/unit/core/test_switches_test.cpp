// Developer test switches (rex/test_switches.h): the runtime reads them only through the reader a
// host installs, so a host without one (an end-user build) reads every switch as unset.

#include <cstring>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include <rex/test_switch_names.h>
#include <rex/test_switches.h>

namespace {

const char* ReadOnlyTimerSpin(rex::TestSwitch which) {
  return which == rex::TestSwitch::kTimerSpin ? "1" : nullptr;
}

// Puts back the reader the test executable had (none: it is not built from rex_app.cpp).
struct ReaderRestore {
  ~ReaderRestore() { rex::SetTestSwitchReader(nullptr); }
};

}  // namespace

TEST_CASE("Test switches read as unset without a reader", "[test_switches]") {
  ReaderRestore restore;
  rex::SetTestSwitchReader(nullptr);
  for (uint32_t i = 0; i < uint32_t(rex::TestSwitch::kCount); ++i) {
    CHECK(rex::GetTestSwitch(rex::TestSwitch(i)) == nullptr);
  }
}

TEST_CASE("Test switches come from the installed reader", "[test_switches]") {
  ReaderRestore restore;
  rex::SetTestSwitchReader(&ReadOnlyTimerSpin);
  const char* spin = rex::GetTestSwitch(rex::TestSwitch::kTimerSpin);
  REQUIRE(spin != nullptr);
  CHECK(std::strcmp(spin, "1") == 0);
  CHECK(rex::GetTestSwitch(rex::TestSwitch::kVulkanWrapPs) == nullptr);
  // Out of range: never passed to the reader.
  CHECK(rex::GetTestSwitch(rex::TestSwitch::kCount) == nullptr);

  rex::SetTestSwitchReader(nullptr);
  CHECK(rex::GetTestSwitch(rex::TestSwitch::kTimerSpin) == nullptr);
}

TEST_CASE("Test switches: every switch has its variable", "[test_switches]") {
  for (uint32_t i = 0; i < uint32_t(rex::TestSwitch::kCount); ++i) {
    const char* variable = rex::TestSwitchVariable(rex::TestSwitch(i));
    REQUIRE(variable != nullptr);
    CHECK(std::string(variable).rfind("FM4_", 0) == 0);
  }
  CHECK(rex::TestSwitchVariable(rex::TestSwitch::kCount) == nullptr);
}
