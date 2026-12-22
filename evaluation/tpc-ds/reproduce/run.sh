#!/bin/sh
# Produce EXPLAIN ANALYZE of each query without and with pg_middleout.
#   usage: ./run.sh [database] [output directory]
# Uses the usual libpq environment (PGHOST, PGPORT, PGUSER). TIMEOUT limits
# each statement (default 10min). pg_middleout must be installed; it is loaded
# per session with LOAD, no shared_preload_libraries change is needed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
DB=${1:-tpcds}
OUT=${2:-$HERE/../explain}
TIMEOUT=${TIMEOUT:-10min}
mkdir -p "$OUT"

for q in q01 q30 q81 q06; do
	for mode in without with; do
		f="$OUT/${q}_${mode}.txt"
		{
			cat "$HERE/session.sql"
			echo "SET statement_timeout = '$TIMEOUT';"
			if [ "$mode" = with ]; then
				echo "LOAD 'pg_middleout';"
			fi
			printf 'EXPLAIN (ANALYZE, BUFFERS) '
			cat "$HERE/../queries/$q.sql"
		} | psql -X -q -d "$DB" > "$f" 2>&1
		if grep -q "statement timeout" "$f"; then
			{
				echo "-- EXPLAIN ANALYZE was cancelled after $TIMEOUT. Estimated plan:"
				{ cat "$HERE/session.sql"; printf 'EXPLAIN '; cat "$HERE/../queries/$q.sql"; } \
					| psql -X -q -d "$DB"
			} > "$f"
		fi
		echo "$q $mode: $(grep -E 'Execution Time|cancelled' "$f" | head -1)"
	done
done
