PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=sharepoint
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# DuckDB 2.0 no longer versions itself from `git describe`: unless the
# DUCKDB_VERSION env var (or OVERRIDE_GIT_DESCRIBE) names the release, it
# builds as `v2.0.0-devN` and stamps the artifact with the commit hash, which
# no stock DuckDB loads. extension-ci-tools' distribution workflow sets
# DUCKDB_VERSION; a plain `make` (local, Checks.yml) did not. Take it from the
# submodule's EXACT tag, so a checkout off a tag still stamps a hash and
# `make check_stamp` still fails on it. v1.5.6 ignores the variable.
ifeq ($(strip $(DUCKDB_VERSION)),)
DUCKDB_VERSION := $(shell git -C $(PROJ_DIR)duckdb describe --tags --exact-match HEAD 2>/dev/null)
export DUCKDB_VERSION
endif

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# ---------------------------------------------------------------------------
# extension-ci-tools defines `test: test_release`, which runs only the SQL
# suite. That would make `make test` green while the Catch2 pure-logic binary
# was never executed. Override so the headline target runs BOTH layers.
# ---------------------------------------------------------------------------
.PHONY: test
test: unit_test test_release

# ---------------------------------------------------------------------------
# Catch2 unit tests -- pure logic, no DuckDB linkage, no network, no
# credentials. Always runnable by anyone who can build.
# ---------------------------------------------------------------------------
.PHONY: unit_test
unit_test: release
	@if [ ! -x build/release/test/sharepoint_unit_tests ]; then \
		echo "build/release/test/sharepoint_unit_tests not found -- check Catch2 in vcpkg.json"; \
		exit 1; \
	fi
	./build/release/test/sharepoint_unit_tests --reporter console::out=-

# ---------------------------------------------------------------------------
# Live SQL tests against a REAL Microsoft Graph / SharePoint tenant. Without
# credentials these skip cleanly via `require-env`, so `make test` stays green
# for a developer who has none. test_live FAILS LOUDLY when they are absent.
# ---------------------------------------------------------------------------
.PHONY: test_live
test_live: release
	@./scripts/run_live_tests.sh

# ---------------------------------------------------------------------------
# Device-code sign-in for the delegated live tests: prints ONLY the
# verification URL and user code; the refresh token goes to the git-ignored
# .env.sharepoint.delegated. Needs SHAREPOINT_TENANT_ID and
# SHAREPOINT_DELEGATED_CLIENT_ID.
# ---------------------------------------------------------------------------
.PHONY: delegated_login
delegated_login:
	@python3 scripts/delegated_login.py

# The same for a personal Microsoft account: needs SHAREPOINT_PERSONAL_CLIENT_ID,
# writes .env.sharepoint.personal.
.PHONY: delegated_login_personal
delegated_login_personal:
	@python3 scripts/delegated_login.py --personal

# ---------------------------------------------------------------------------
# The duckdb submodule must sit on the tag we ship against.
# ---------------------------------------------------------------------------
.PHONY: check_pin
check_pin:
	@./scripts/check_duckdb_pin.sh

# ---------------------------------------------------------------------------
# Credential hygiene. Fails if anything matching a secret pattern is tracked.
# ---------------------------------------------------------------------------
.PHONY: check_credentials
check_credentials:
	@./scripts/check_no_credentials.sh

# ---------------------------------------------------------------------------
# musl (an opt-in DuckDB distribution target) does not pull <cstdint> in
# transitively the way glibc does; a missing include breaks only that target.
# ---------------------------------------------------------------------------
.PHONY: check_cstdint
check_cstdint:
	@./scripts/check_cstdint.sh

# ---------------------------------------------------------------------------
# The SHIPPED artifact, not the statically linked shell: it must be stamped
# for the pinned DuckDB, link only platform libs, and load into a stock CLI.
# ---------------------------------------------------------------------------
.PHONY: check_stamp
check_stamp: release
	@./scripts/check_extension_stamp.sh

.PHONY: smoke_static
smoke_static: release
	@./scripts/check_static_linkage.sh \
		build/release/extension/sharepoint/sharepoint.duckdb_extension

.PHONY: smoke_loadable
smoke_loadable: release
	@./scripts/smoke_loadable.sh

# ---------------------------------------------------------------------------
# Live end-to-end harness (Python + uv), ported from duckdb-gdrive: what SQL
# tests cannot express -- a change made OUTSIDE a running DuckDB process, a
# restart, a multi-threaded scan. Needs SHAREPOINT_* credentials (environment
# or a git-ignored .env.sharepoint). Every test works in its own scratch
# folder under /_duckdb_sharepoint_e2e and deletes it on teardown.
# ---------------------------------------------------------------------------
.PHONY: e2e
e2e: release
	@cd e2e && uv run --locked pytest -v

# Delete scratch folders crashed runs leaked (older than 24 h).
.PHONY: sweep_orphans
sweep_orphans:
	@cd e2e && uv run python -m helpers.sweep

# The shared VFS functions must stay identical to duckdb-gdrive's copy (both
# register them; whichever loads first wins). Needs a sibling checkout.
.PHONY: check_vfs_parity
check_vfs_parity:
	@./scripts/check_vfs_parity.sh
