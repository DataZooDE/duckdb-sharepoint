#include <catch2/catch_test_macros.hpp>

#include "sharepoint_token_policy.hpp"

#include <cstdint>

using duckdb::sharepoint::kTokenRefreshSlackSeconds;
using duckdb::sharepoint::NormalizeMaxAgeSeconds;

TEST_CASE("the debug token cap refuses negatives and clamps caps inside the refresh slack", "[token]") {
	int64_t effective = -7;
	REQUIRE_FALSE(NormalizeMaxAgeSeconds(-1, effective));
	REQUIRE(NormalizeMaxAgeSeconds(0, effective));
	REQUIRE(effective == 0);
	REQUIRE(NormalizeMaxAgeSeconds(1, effective));
	REQUIRE(effective == kTokenRefreshSlackSeconds + 1);
	REQUIRE(NormalizeMaxAgeSeconds(kTokenRefreshSlackSeconds, effective));
	REQUIRE(effective == kTokenRefreshSlackSeconds + 1);
	REQUIRE(NormalizeMaxAgeSeconds(kTokenRefreshSlackSeconds + 1, effective));
	REQUIRE(effective == kTokenRefreshSlackSeconds + 1);
	REQUIRE(NormalizeMaxAgeSeconds(3600, effective));
	REQUIRE(effective == 3600);
}
