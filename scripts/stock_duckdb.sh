#!/usr/bin/env bash
# Print the path of an official DuckDB CLI (linux_amd64), downloading it once into build/cli/.
# Usage: scripts/stock_duckdb.sh v2.0.1|v1.5.6
set -euo pipefail
V="$1"
DIR="$(cd "$(dirname "$0")/.." && pwd)/build/cli/$V"
case "$V" in
v2.0.1) FILE=duckdb-cli-linux-amd64.tar.gz SHA=b676268be4d39e4e41a904442c9796c9914e645cc085c7505f048f2c992b5eca ;;
v1.5.6) FILE=duckdb_cli-linux-amd64.gz SHA=cce2687a38681db644c248198b99ecd86170ff47e324c5f33e50c0042f142839 ;;
*) echo "no pinned checksum for DuckDB $V (edit $0)" >&2; exit 1 ;;
esac
if [ ! -x "$DIR/duckdb" ]; then
	mkdir -p "$DIR"
	curl -fsSLo "$DIR/$FILE" "https://github.com/duckdb/duckdb/releases/download/$V/$FILE"
	echo "$SHA  $DIR/$FILE" | sha256sum -c - >&2
	case "$FILE" in *.tar.gz) tar -xzf "$DIR/$FILE" -C "$DIR" ;; *) gunzip -c "$DIR/$FILE" >"$DIR/duckdb" ;; esac
	chmod +x "$DIR/duckdb"
fi
echo "$DIR/duckdb"
