#!/bin/sh
# Build the TPC-DS data generator, generate scale factor 1 and load the tables
# that q01, q06, q30 and q81 read into a new database.
#   usage: ./load.sh [database] [work directory]
# Needs git, a C compiler, flex/bison and psql/createdb in PATH; uses the usual
# libpq environment (PGHOST, PGPORT, PGUSER). The loading role must be allowed
# to run server-side COPY FROM a file (superuser or pg_read_server_files), and
# the server must be able to read the work directory.
set -eu
DB=${1:-tpcds}
WORK=${2:-$(pwd)/tpcds-work}
SCALE=1
TABLES="date_dim store item customer customer_address store_sales store_returns catalog_returns web_returns"

mkdir -p "$WORK"
cd "$WORK"

# 1. Generator: https://github.com/gregrahn/tpcds-kit
#    (gcc >= 10 needs -fcommon to link it)
[ -d tpcds-kit ] || git clone --depth 1 https://github.com/gregrahn/tpcds-kit.git
make -C tpcds-kit/tools OS=LINUX LINUX_CFLAGS="-g -Wall -fcommon" > make.log 2>&1

# 2. Data: dsdgen output is deterministic for a given scale factor.
#    -TERMINATE N drops the trailing '|' that COPY would reject.
mkdir -p data
(cd tpcds-kit/tools && ./dsdgen -SCALE $SCALE -DIR "$WORK/data" -TERMINATE N -FORCE Y > /dev/null)

# 3. Schema (all TPC-DS tables, with primary keys) and data
createdb "$DB"
psql -X -q -v ON_ERROR_STOP=1 -d "$DB" -f tpcds-kit/tools/tpcds.sql
for t in $TABLES; do
	psql -X -q -v ON_ERROR_STOP=1 -d "$DB" \
		-c "COPY $t FROM '$WORK/data/$t.dat' WITH (DELIMITER '|', NULL '')"
done

# 4. Statistics. A target of 2500 samples 750,000 rows, so for every table here
#    except store_sales (2.88M rows) ANALYZE reads the whole table and the
#    statistics do not depend on sampling.
psql -X -q -v ON_ERROR_STOP=1 -d "$DB" \
	-c "SET default_statistics_target = 2500" -c "VACUUM (ANALYZE)"
echo "database $DB is ready"
