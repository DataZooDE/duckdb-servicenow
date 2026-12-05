#!/usr/bin/env bash
# A stand-in browser for servicenow_login tests (setting servicenow_login_browser_command): opens the authorization URL and
# follows the redirect to the extension's loopback listener, as a browser would after the user consented.
# With TEST_BROWSER_TAMPER=1 (or when called as test_browser_tamper.sh) it changes the state on the way.
set -euo pipefail
url="$1"
loc="$(curl --noproxy '*' -s -o /dev/null -w '%{redirect_url}' "$url")"
case "$(basename "$0")" in
test_browser_tamper.sh) loc="$(echo "$loc" | sed -E 's/state=[^&]*/state=forged/')" ;;
esac
curl --noproxy '*' -s -o /dev/null "$loc" || true
