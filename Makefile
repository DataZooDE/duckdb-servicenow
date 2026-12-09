PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

EXT_NAME=servicenow
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# DuckDB 2.0 stamps a commit hash unless DUCKDB_VERSION names the release, and
# no stock DuckDB then loads the artifact (pitfall inherited from
# duckdb-sharepoint). Take it from the submodule's exact tag.
ifeq ($(strip $(DUCKDB_VERSION)),)
DUCKDB_VERSION := $(shell git -C $(PROJ_DIR)duckdb describe --tags --exact-match HEAD 2>/dev/null)
export DUCKDB_VERSION
endif

# One compilation per 3 GB of memory: GitHub's small runners were killed half-way with one per core and two more.
ifeq ($(shell uname -s),Linux)
export CMAKE_BUILD_PARALLEL_LEVEL ?= $(shell python3 $(PROJ_DIR)scripts/build_jobs.py 2>/dev/null || echo 2)
endif

include extension-ci-tools/makefiles/duckdb_extension.Makefile

# `make test` must run every offline layer, not just the SQL suite.
# `make test` builds first (on 1.5 the ci-tools put their SQL suite before our prerequisites). `make
# test_release` alone must not build: the distribution pipeline runs it outside the build container.
ifneq ($(filter test,$(MAKECMDGOALS)),)
test_release test_release_internal: release
endif
.PHONY: test
test: check_scripts unit_test test_release mock_test mock_contract test_mock test_stories test_readme test_skills test_e2e

# Catch2: pure logic, no DuckDB linkage, no network.
.PHONY: unit_test
unit_test: release
	./build/release/test/servicenow_unit_tests --reporter console::out=-

# The ServiceNow API mock's own test suite (Python, uv).
.PHONY: mock_test
mock_test:
	cd mock && uv run --locked pytest -q

# The API assumptions (docs/assumptions.md) as executable tests (mock/contract/README.md).
.PHONY: mock_contract pdi_contract
mock_contract:
	cd mock && uv run --locked pytest contract -q -rs --target=mock
pdi_contract:
	cd mock && ../scripts/with_pdi_env.sh uv run --locked pytest contract -q -rs --target=pdi

# Offline checks of the scripts that handle credentials.
.PHONY: check_scripts
check_scripts:
	scripts/test_no_credentials.sh
	scripts/test_with_pdi_env.sh
	scripts/check_no_credentials.sh
	scripts/check_mock_tests_reset.sh

# SQL logic tests against a mock instance started on a free loopback port.
.PHONY: test_mock
test_mock: release
	@./scripts/run_mock_sql_tests.sh

# The same SQL suites against a real ServiceNow instance (PDI). Needs
# credentials in .env (scripts/with_pdi_env.sh).
.PHONY: test_pdi
test_pdi: release
	@./scripts/run_pdi_sql_tests.sh

# End-user stories (test/sql/stories) against the mock, the README's SQL in a stock CLI, and the Claude Code plugin's skills.
.PHONY: test_stories test_readme test_skills
test_stories: release
	scripts/run_story_tests.sh
test_readme: release
	scripts/run_readme_tests.sh
test_skills: release
	scripts/run_skills_tests.sh

# Every native suite under AddressSanitizer and UBSan, with DuckDB's assertions on (build/sanitize).
.PHONY: sanitize sanitize_build
sanitize_build:
	mkdir -p build/sanitize
	cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_RELEASE_FLAGS) $(VCPKG_MANIFEST_FLAGS) -DCMAKE_BUILD_TYPE=Release \
	  -DFORCE_ASSERT=1 -DDISABLE_VPTR_SANITIZER=1 -DCMAKE_CXX_FLAGS="-g1" -S $(DUCKDB_SRCDIR) -B build/sanitize
	cmake --build build/sanitize --config Release
sanitize: sanitize_build
	scripts/run_sanitized_tests.sh build/sanitize

# The suites with several streams and connections under ThreadSanitizer (build/tsan).
.PHONY: tsan tsan_build
tsan_build:
	mkdir -p build/tsan
	cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_RELEASE_FLAGS) $(VCPKG_MANIFEST_FLAGS) -DCMAKE_BUILD_TYPE=Release \
	  -DENABLE_THREAD_SANITIZER=1 -DENABLE_SANITIZER=0 -DENABLE_UBSAN=0 -DCMAKE_CXX_FLAGS="-g1" -S $(DUCKDB_SRCDIR) -B build/tsan
	cmake --build build/tsan --config Release
tsan: tsan_build
	scripts/run_tsan_tests.sh build/tsan

# TLS, proxies, cancellation, sandbox: through a stock CLI (mock/e2e).
.PHONY: test_e2e
test_e2e: release
	scripts/run_e2e_tests.sh

# The shipped artifact in a stock DuckDB CLI of the same version.
.PHONY: smoke_loadable
smoke_loadable: release
	scripts/smoke_loadable.sh

.PHONY: check_pin
check_pin:
	scripts/check_duckdb_pin.sh
