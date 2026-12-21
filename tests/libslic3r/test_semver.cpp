#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "libslic3r/Semver.hpp"

#include <string>
#include <tuple>

using namespace Slic3r;

TEST_CASE("A dev build ranks above its alpha and beta and below its release", "[Semver]") {
    const auto [lower, higher] = GENERATE(table<std::string, std::string>({
        { "2.5.0-alpha", "2.5.0-dev" },
        { "2.5.0-beta",  "2.5.0-dev" },
        { "2.5.0-rc",    "2.5.0-dev" },
        { "2.5.0-alpha", "2.5.0-beta" },
        { "2.5.0-dev",   "2.5.0" },
        { "2.4.2",       "2.5.0-dev" },
        { "2.5.0",       "2.6.0-dev" },
    }));
    INFO(lower << " < " << higher);
    const Semver lo(lower);
    const Semver hi(higher);
    CHECK(lo < hi);
    CHECK(hi > lo);
    CHECK_FALSE(hi < lo);
}

TEST_CASE("Two dev builds of the same version are equal", "[Semver]") {
    CHECK(Semver("2.5.0-dev") == Semver("2.5.0-dev"));
}

TEST_CASE("An OrcaMartelo build is up to date with the OrcaSlicer release it is based on", "[Semver]") {
    const Semver build("2.5.4-build00123");
    CHECK(build < Semver("2.5.4-build00124"));
    CHECK(build.without_build_number() == Semver("2.5.4"));
    CHECK(build.without_build_number() < Semver("2.5.5"));
    // Only the build number is dropped: a prerelease is still older than its release.
    CHECK(Semver("2.5.0-alpha00123").without_build_number() < Semver("2.5.0"));
    CHECK(Semver("2.5.4").without_build_number() == Semver("2.5.4"));
}
