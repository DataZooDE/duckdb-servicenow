#!/usr/bin/env bash
# End-user stories (test/sql/stories) against the mock.
# Usage: scripts/run_story_tests.sh [build_dir] [test_glob]
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD="${1:-build/release}" GLOB="${2:-test/sql/stories/*}"
export SERVICENOW_STORY_USER=admin SERVICENOW_STORY_PASSWORD=mockpass
exec scripts/with_mock.sh bash -c 'SERVICENOW_STORY_URL="$SERVICENOW_MOCK_URL" scripts/unittest_no_skips.sh "$0" "$1"' "$BUILD" "$GLOB"
