# pg_middleout

An optimiser-helper extension that adds a top-down pass after PostgreSQL's
normal bottom-up planning ("middle-out"), giving the planner a few paths it
wouldn't reach on its own.

## Overview

The first feature is **subplan memoization**. A correlated subquery that the
planner cannot pull up into a join becomes a `SubPlan`, and that `SubPlan` is
re-executed for every outer row — even when the same correlation values recur.
Core PostgreSQL only attaches a `Memoize` cache to the inner side of a
parameterised nested loop, never to such a `SubPlan`, so the repeated work is
left on the table. This is common in ORM- and tool-generated SQL, where a join
is often expressed as a correlated scalar subquery.

### Why core cannot do this, and why a separate pass is needed

The obstacle is one of ordering. A `SubPlan` is built during the parent query's
*expression preprocessing* — before the parent's own paths are generated. At
that moment the planner knows neither **how many times** the subplan will be
executed nor **the distribution of its parameter values**: both depend on where
the subplan ends up in the finished upper plan, and both are exactly what
`Memoize` costing needs (the number of calls and the number of distinct keys,
which together give the cache hit ratio). Those numbers only exist once
upper-query planning has finished — by which point every subplan has already
been planned and frozen. (Core acknowledges the same difficulty in
`make_subplan`, where it cannot decide a hashed vs. plain EXISTS subplan because
it is "much too early in planning the outer query to be able to guess" the
execution count, and defers that one choice to `setrefs.c`.)

`pg_middleout` resolves this chicken-and-egg by running *after* upper-query
planning, when the calling context is finally known: when caching then looks
profitable, it caps the subplan with a `Memoize` node keyed on the correlation
parameters, so a repeated parameter set returns the cached result instead of
re-running the subplan.

## How it works

The extension installs `create_upper_paths_hook` and runs once the final upper
relation has been planned (`UPPERREL_FINAL`):

1. It walks the chosen cheapest path tree and collects the correlated `SubPlan`
   nodes in each node's target list and qualifiers.
2. For each candidate it builds a `Memoize` path over the subplan's chosen path,
   keyed on the correlation parameters, and estimates its rescan cost using the
   same model core uses for nested-loop Memoize. Where core has no statistics
   for a key — typically a column of a CTE or subquery grouped by several
   columns, which PostgreSQL 18 and older do not look through — the extension
   traces the key to the column it is taken from and uses that column's number
   of distinct values as an upper bound, instead of assuming that every call
   brings a new key. An `EXISTS` subplan stops at its first row, so its
   `Memoize` is single-row: a cache entry is complete after that row, and a
   key that has rows is cached like one that has none.
3. If memoization is predicted to win (or `force_memoize_subplan` is on), it
   swaps the plan the `SubPlan` points to — addressed by `plan_id` in the global
   subplans list — for the `Memoize`-capped plan. The `SubPlan` node itself is
   left untouched.

The decision is made at plan time from the planner's row estimates, not at run
time. The number of executions depends on where the `SubPlan` sits: once per
emitted row in a target list; once per examined row in a qual (the rows that
pass the qual divided by its selectivity), including the join clauses a
parameterised scan enforces; and all of that once more for every rescan of the
inner side of a Nested Loop. Below a Gather, per-worker estimates are scaled
back by the parallel divisor.

## Building and enabling

Built like any contrib module:

```
make
make install
```

Because the feature is driven by a planner hook, the library must be loaded into
the backend — either per session:

```sql
LOAD 'pg_middleout';
```

or for the whole instance via `shared_preload_libraries = 'pg_middleout'` in
`postgresql.conf` (requires a restart).

```sql
LOAD 'pg_middleout';
EXPLAIN (COSTS OFF)
SELECT count(*) FROM upper u
WHERE u.y < (SELECT avg(s.x) FROM sub s WHERE s.x = u.x);
--  ...
--  Filter: ((u.y)::numeric < (SubPlan expr_1))
--  SubPlan expr_1
--    ->  Memoize
--          Cache Key: u.x
--          ->  Aggregate ...
```

## Configuration

- `pg_middleout.memoize_subplan` (`USERSET`, default `on`)
  Enable/disable caching results of correlated subplans. It is similar to how a
  nested-loop join caches its inner side to avoid unnecessary rescanning.

- `pg_middleout.force_memoize_subplan` (`SUSET`, default `off`)
  Skip the extension's own cost check and always insert the `Memoize` node for
  any eligible subplan. Intended mainly for debugging and testing.

- `pg_middleout.keyed_lookup` (`USERSET`, default `off`)
  Let a correlated subplan be served by a `KeyedLookup` when it is estimated to
  be much cheaper than the plain subplan and than `Memoize`; see
  [Choosing the strategy](#choosing-the-strategy).

- `pg_middleout.keyed_lookup_margin` (`USERSET`, default `10`, hidden)
  How many times cheaper a `KeyedLookup` must be estimated to be chosen.
  Meant for tuning.

- `pg_middleout.force_keyed_lookup` (`SUSET`, default `off`)
  Apply `KeyedLookup` to every eligible subplan `Memoize` didn't take, without
  costing. Intended for testing.

- `pg_middleout.keyed_lookup_mem_limit` (`USERSET`, default `256MB`)
  Memory a `KeyedLookup` hash table may use.

`Memoize` also respects the core `enable_memoize` setting: turning that off
disables this extension's memoization too.

## What is (not) memoized

To stay correct and conservative, a subplan is **skipped** when it:

- is not correlated (carries no parameters to key the cache on);
- references query levels above its immediate parent;
- uses the min/max-aggregate optimisation (its correlated InitPlans don't
  survive being wrapped in `Memoize`);
- contains grouping sets;
- contains volatile functions anywhere in its tree — caching would change how
  often a volatile function such as `random()` or `nextval()` is evaluated.

This is an early-stage feature; thorough testing is recommended before relying
on it in production, which is why `force_memoize_subplan` is restricted to
superusers.

## KeyedLookup (experimental)

`Memoize` only helps when correlation values repeat. When every outer row
brings a new key, a correlated subquery is still executed once per row, and
without a suitable index each execution scans the inner table again.
`KeyedLookup` scans it once: the scan/join part of the subquery is executed a
single time and hashed by the correlation keys, and every call of the
`SubPlan` takes the rows of its key from the hash table. Everything above
the scan/join part - aggregation, `HAVING`, `DISTINCT`, window functions,
`ORDER BY`, `LIMIT` and the target list - still runs per call, over the rows
of the requested key only, as in the correlated plan.

```sql
SET pg_middleout.force_keyed_lookup = on;
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM comments c WHERE c.postid = p.id)
FROM posts p;
--  Seq Scan on posts p
--    SubPlan expr_1
--      ->  Aggregate
--            ->  Custom Scan (KeyedLookup)
--                  Lookup Key: kl_key1 = p.id
--                  ->  Seq Scan on comments c
```

To get there, the subquery is rewritten as

```sql
SELECT <target list, GROUP BY, HAVING, ...>
FROM (SELECT <columns they need>, c.postid AS kl_key1
      FROM comments c WHERE <other clauses> OFFSET 0) s
WHERE s.kl_key1 = $outer
```

and planned again as the new plan of the same `SubPlan`; the scan on `s` with
the parameter filter then becomes the `KeyedLookup`. Since the upper part only
sees the rows of the requested key, an aggregate over a missing key returns
what it returns over an empty input (`count(*) = 0`), a scalar subquery with
two rows for a key fails only when that key is looked up, and expressions or
aggregates that would fail for other keys (a NULL key in `json_object_agg`, a
float overflow in `sum`) are never evaluated for them. Only the remaining
`WHERE` clauses and the key expressions are evaluated for all rows, as on the
build side of a hash join; SQL doesn't fix the evaluation order of `WHERE`
clauses anyway.

### Choosing the strategy

With `pg_middleout.keyed_lookup` on, every eligible `SubPlan` is costed three
ways over the number of calls estimated for its position: as it is, with
`Memoize`, and with `KeyedLookup`. For `KeyedLookup` the rewritten query is
planned, and the cost of the `SubPlan` is split as for a hashed one: the
build - one execution of the scan/join part, hashing and storing its rows -
is paid once, and every call pays the lookup and the upper part over the rows
of one key. If the table is expected not to fit under
`keyed_lookup_mem_limit`, the share of the calls that would go to the
fallback is charged as plain calls.

`KeyedLookup` is chosen only when it is estimated to be cheaper than both
other strategies by `pg_middleout.keyed_lookup_margin` times (10 by default).
The margin keeps the choice to the cases where it wins by far - typically no
usable index, so that every call of the correlated plan scans the inner
relation again - and away from those where the estimate itself can be off by
a few times, such as an index probe on data cached in memory. Otherwise
`Memoize` and the plain `SubPlan` compete as before.

```sql
SET pg_middleout.keyed_lookup = on;
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM inner_tbl i WHERE i.k = o.k) FROM outer_tbl o;
--  Seq Scan on outer_tbl o
--    SubPlan expr_1
--      ->  Aggregate
--            ->  Custom Scan (KeyedLookup)       -- no index on inner_tbl.k
--                  Lookup Key: kl_key1 = o.k
--                  ->  Seq Scan on inner_tbl i
--                  ->  Seq Scan on inner_tbl i_1
--                        Filter: (k = o.k)
```

A forced `Memoize` is not compared with anything. `KeyedLookup` is not
considered for a `SubPlan` below a Gather, where every process would build a
table of its own (core doesn't put correlated `SubPlan`s there as of
PostgreSQL 19); the build itself may use a parallel plan.

When `pg_middleout.force_keyed_lookup` (`SUSET`, default `off`) is on, the
order is fixed instead and there is no costing: `Memoize`, costed or forced,
goes first, and `KeyedLookup` takes every eligible `SubPlan` that `Memoize`
didn't take. With `pg_middleout.memoize_subplan = off`, `KeyedLookup` takes
every eligible `SubPlan`, which is how the tests of the node itself run it.

### Eligibility and memory

A subquery is eligible when:

- at least one top-level `WHERE` clause is `inner_expr = outer_column` with a
  strict, hashable equality operator (cross-type operators such as
  `bigint = integer` work);
- its `FROM` list and other `WHERE` clauses don't reference the parent query;
  the target list, `HAVING` and `LIMIT` may reference the parent's columns;
- nothing references query levels above the parent;
- it has no sublinks or CTEs (they would become subplans with `plan_id`s
  above the one of the `SubPlan` itself, which the executor can't handle),
  no grouping sets, set operations, `FOR UPDATE` or volatile functions.

The hash table keeps the rows of the scan/join part, like the build side of
a hash join, and the upper part is re-evaluated on every call. The table is
limited by `pg_middleout.keyed_lookup_mem_limit` (default `256MB`). When it
gets full while being built, half of the hash space is evicted - the rows of
the keys whose hash has the next bit set are freed and no longer accepted -
and so on until it fits. The keys that stay keep all their rows. The evicted
ones are served by a second child, a per-call plan of the scan/join part with
the correlation clauses put back, which works like the original correlated
plan (index scans included):

```
->  Custom Scan (KeyedLookup)
      Lookup Key: kl_key1 = o.id
      Kept Hash Space: 1/4          -- EXPLAIN ANALYZE, after an overflow
      Fallback Calls: 2229
      ->  Seq Scan on i                         -- once, hashed
      ->  Bitmap Heap Scan on i i_1             -- per call, evicted keys
            Recheck Cond: (k = o.id)
```

Unlike decorrelation in DuckDB, which first collects the keys present on the
outer side, `KeyedLookup` hashes the rows of all keys.
