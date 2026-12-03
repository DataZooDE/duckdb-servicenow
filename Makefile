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

include extension-ci-tools/makefiles/duckdb_extension.Makefile

# `make test` must run every offline layer, not just the SQL suite.
.PHONY: test
test: unit_test test_release mock_test test_mock

# Catch2: pure logic, no DuckDB linkage, no network.
.PHONY: unit_test
unit_test: release
	./build/release/test/servicenow_unit_tests --reporter console::out=-

# The ServiceNow API mock's own test suite (Python, uv).
.PHONY: mock_test
mock_test:
	cd mock && uv run --locked pytest -q

# SQL logic tests against a mock instance started on a free loopback port.
.PHONY: test_mock
test_mock: release
	@./scripts/run_mock_sql_tests.sh

# The same SQL suites against a real ServiceNow instance (PDI). Needs
# SERVICENOW_PDI_URL; credentials are injected outside this repo.
.PHONY: test_pdi
test_pdi: release
	@./scripts/run_pdi_sql_tests.sh

.PHONY: check_pin
check_pin:
	@. scripts/duckdb_version.env && test "$$(git -C duckdb rev-parse HEAD)" = "$$DUCKDB_SHA" \
	  && echo "duckdb pinned at $$DUCKDB_TAG" || (echo "duckdb submodule is not on $$DUCKDB_TAG"; exit 1)
