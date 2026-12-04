#!/usr/bin/env bash
# Fail if anything credential-shaped is tracked by git (.gitignore does not stop `git add -f`).
# Usage: scripts/check_no_credentials.sh [repo_root]
set -euo pipefail
cd "${1:-$(dirname "$0")/..}"
fail=0
err() { echo "ERROR: $*"; fail=1; }

while IFS= read -r f; do
	case "$f" in
	*.example)
		if grep -qE '^[A-Z_]+=.+' "$f"; then err "$f carries a value (keep example files empty)"; fi ;;
	.env | .env.* | */.env | */.env.* | *.pem | *.pfx | *.key) err "credential-shaped file is tracked: $f" ;;
	esac
done < <(git ls-files)

# -l: name the file, never echo the match.
scan() { # scan <what> <regex>
	local hits
	hits="$(git grep -lPI -e "$2" -- . ':!*.lock' ':!scripts/test_no_credentials.sh' || true)"
	if [ -n "$hits" ]; then err "$1 in: $(echo "$hits" | tr '\n' ' ')"; fi
}
scan "a personal developer instance host" 'dev(?!12345\.)[0-9]{5,}\.service-now\.com'  # dev12345 is the placeholder
scan "a Basic authorization header" '[Bb]asic [A-Za-z0-9+/]{20,}={0,2}'
scan "a JWT" 'eyJ[A-Za-z0-9_-]{20,}\.'

[ "$fail" -eq 0 ] && echo "check_no_credentials: clean"
exit "$fail"
