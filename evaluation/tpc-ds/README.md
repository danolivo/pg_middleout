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
| q01 | 117 392 ms | 126 ms | ×930 | 50 441 → 7 (`ctr_store_sk`) |
| q06 | 81 275 ms | 433 ms | ×188 | 25 904 → 11 (`i_category`) |
| q30 | 7 442 ms | 92 ms | ×81 | 13 143 → 52 (`ctr_state`) |
| q81 | 32 313 ms | 152 ms | ×212 | 27 598 → 52 (`ctr_state`) |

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

## How the cost model finds these plans

`pg_middleout` chooses memoization by cost, using the same Memoize cost model
core PostgreSQL uses for nested-loop
[Memoize](https://www.postgresql.org/docs/current/runtime-config-query.html#GUC-ENABLE-MEMOIZE):
the expected number of calls and the number of distinct cache keys give the
hit ratio. All four plans above are chosen this way, with no forcing.

In q06 the cache key `i.i_category` is a table column with statistics, and the
estimated cost of the subplan calls drops from 27.2 million to 15.4 thousand.

In q01, q30 and q81 the cache key is a column of a CTE that is grouped by two
columns:

```sql
with customer_total_return as (
  select sr_customer_sk as ctr_customer_sk, sr_store_sk as ctr_store_sk, ...
  from store_returns, date_dim where ...
  group by sr_customer_sk, sr_store_sk)
```

Up to PostgreSQL 18 the statistics lookup follows a column into a CTE or a
subquery, but stops at a `GROUP BY` with more than one grouping column. The
number of distinct keys is then unknown, the cost model assumes that every
call brings a new key, and memoization looks useless. Yet a grouping column
can only carry the values of the column it is taken from, so that column's
number of distinct values is a safe upper bound. When core finds no
statistics, `pg_middleout` traces the key through grouped CTEs and subqueries
to such a column (`store_returns.sr_store_sk`, `customer_address.ca_state`)
and uses its number of distinct values:

| query | estimated cost of the subplan calls: plain → memoized |
|---|---|
| q01 | 43 517 → 209 |
| q30 | 2 442 → 385 |
| q81 | 11 232 → 823 |

The number of calls is still underestimated — the planner expects 1 390 calls
in q01, and 50 441 happen — but with seven distinct keys memoization wins
either way. The PostgreSQL development branch looks through grouping columns
on its own, so there the extension gets these statistics from core.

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
