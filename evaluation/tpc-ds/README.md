# pg_middleout on TPC-DS

Four [TPC-DS](https://www.tpc.org/tpcds/) queries — q01, q06, q30 and q81 —
contain a correlated scalar subquery with an aggregate. PostgreSQL cannot pull
such a subquery up into a join, so it becomes a `SubPlan` that is executed once
per outer row, although the correlation key takes only a handful of distinct
values. These are the queries where subplan memoization changes the most, and
this directory shows `EXPLAIN ANALYZE` of each one without and with
`pg_middleout`.

## Results

TPC-DS scale factor 1, PostgreSQL 18.7, data in the OS page cache, 2-vCPU
x86-64 virtual machine. Planner settings are PostgreSQL defaults
(`reproduce/session.sql`). The database was built with `reproduce/load.sh`
and the plans were taken with `reproduce/run.sh`, so the numbers below come
from exactly the procedure described at the end of this page.

| query | without | with pg_middleout | speed-up | SubPlan executions: calls → misses (cache key) |
|---|---:|---:|---:|---|
| q01 | 117 767 ms | 128 ms | ×917 | 50 441 → 7 (`ctr_store_sk`) |
| q06 | 78 951 ms | 398 ms | ×198 | 25 904 → 11 (`i_category`) |
| q30 | 7 334 ms | 89 ms | ×83 | 13 143 → 52 (`ctr_state`) |
| q81 | 31 843 ms | 152 ms | ×209 | 27 598 → 52 (`ctr_state`) |

Without the extension each call of the `SubPlan` rescans its source: the CTE
`customer_total_return` in q01, q30 and q81, the table `item` in q06. With
`pg_middleout` the `SubPlan` is capped with a `Memoize` node keyed on the
correlation column, so the source is scanned once per distinct key (7 stores,
52 states, 11 item categories) and every other call is a cache hit.

| query | correlated subquery | cache key |
|---|---|---|
| q01 | `avg(ctr_total_return) * 1.2` over `customer_total_return` for the same store | `ctr1.ctr_store_sk` |
| q06 | `avg(i_current_price)` over `item` for the same category | `i.i_category` |
| q30 | `avg(ctr_total_return) * 1.2` over web returns for the same state | `ctr1.ctr_state` |
| q81 | `avg(ctr_total_return) * 1.2` over catalog returns for the same state | `ctr1.ctr_state` |

## Why q01, q30 and q81 need `force_memoize_subplan`

`pg_middleout` chooses memoization by cost, and for q06 it does so on its own:
the estimated cost of the subplans drops from 27.2 million to 15.4 thousand.

In q01, q30 and q81 the cache key is a column of a CTE. A CTE output column has
no statistics, so the number of distinct keys is unknown. In that case the
Memoize cost model — the same one core PostgreSQL uses for nested-loop
[Memoize](https://www.postgresql.org/docs/current/runtime-config-query.html#GUC-ENABLE-MEMOIZE) —
assumes every key is distinct, expects no cache hits, and the memoized plan
comes out slightly more expensive than the plain one (for q01: 43 570 against
43 517). The runs in `explain/` therefore set
`pg_middleout.force_memoize_subplan = on` for these three queries (a
superuser-only setting). The number of calls is underestimated too: the planner
expects 1 390 calls in q01, and 50 441 happen.

Teaching the cost model to look through a CTE column to the column it was
computed from would let the extension pick these plans without forcing.

## Files

- `queries/` — query text produced by `dsqgen -QUALIFY Y` (the qualification
  parameter values) from the [tpcds-kit](https://github.com/gregrahn/tpcds-kit)
  templates, with `LIMIT` syntax.
- `explain/qNN_without.txt`, `explain/qNN_with.txt` — `EXPLAIN (ANALYZE,
  BUFFERS)` output for each query.
- `reproduce/load.sh` — builds the TPC-DS generator, creates scale factor 1
  and loads the nine tables these queries read (about 650 MB with indexes).
- `reproduce/session.sql` — planner settings used for every run.
- `reproduce/run.sh` — runs the queries without and with the extension and
  writes `explain/`.

No data dump is included: `store_sales` alone is about 126 MB compressed, and
`dsdgen` generates exactly the same data for a given scale factor.

## Reproducing

```sh
# PostgreSQL 18 or later with pg_middleout installed (see the top-level README)
export PGHOST=... PGPORT=... PGUSER=...   # a role allowed to COPY FROM a file
./reproduce/load.sh tpcds                 # build tpcds-kit, generate and load SF=1
./reproduce/run.sh tpcds                  # write explain/*.txt
```

`pg_middleout` is loaded per session with `LOAD 'pg_middleout'`; no change to
`shared_preload_libraries` is needed. Timings depend on hardware, but the
number of `SubPlan` executions and cache misses does not.
