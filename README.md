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
   brings a new key.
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

The feature also respects the core `enable_memoize` setting: turning that off
disables this extension's behaviour too.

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
each execution may scan the whole inner table. `KeyedLookup` computes the
subquery once for all keys instead: it removes the correlation clauses, adds
the correlated expressions to the output (and to `GROUP BY`, if the subquery
aggregates), runs that query once and hashes its rows by those expressions.
Each call of the `SubPlan` then becomes a hash lookup.

```sql
SET pg_middleout.force_keyed_lookup = on;
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM comments c WHERE c.postid = p.id)
FROM posts p;
--  Seq Scan on posts p
--    SubPlan expr_1
--      ->  Custom Scan (KeyedLookup)
--            Lookup Key: p.id
--            Miss Result: evaluate subplan once
--            ->  HashAggregate
--                  Group Key: c_1.postid
--                  ->  Seq Scan on comments c_1
--            ->  Aggregate
--                  ->  Seq Scan on comments c
--                        Filter: (postid = p.id)
```

The second child is the original plan. It is kept only for a plain aggregate
(no `GROUP BY`), which returns a row even for a key with no rows: `count(*)`
over an empty input is 0. On the first missing key the original plan is
executed once, and its answer is reused for every other missing key.

So far the node is applied unconditionally, without any costing, to every
eligible `SubPlan` when `pg_middleout.force_keyed_lookup` (`SUSET`, default
`off`) is on. It takes precedence over `Memoize`. It is meant for testing.

A subquery is eligible when:

- every reference to the parent query is a top-level `WHERE` clause
  `inner_expr = outer_column` with a strict, hashable equality operator
  (cross-type operators such as `bigint = integer` work), and nothing
  references query levels above the parent;
- it has no `LIMIT`/`OFFSET`, `DISTINCT`, window functions, grouping sets,
  set operations, set-returning functions in the target list, `FOR UPDATE` or
  volatile functions;
- its target list and `HAVING` can't fail for the rows of other keys: they
  may only use leakproof functions and operators and built-in aggregates. A
  cast such as `relname::regclass` may succeed for the rows the correlated
  query looks at and fail for the others;
- a plain aggregate has no `HAVING` (a group rejected by `HAVING` can't be
  told apart from a missing key);
- with aggregation, the key's default equality must be compatible with the
  correlation operator, and the collations must be deterministic.

The rows of a key are kept in the order the decorrelated plan produced them,
so `ARRAY(SELECT ... ORDER BY ...)` keeps its order. A scalar subquery that
returns more than one row for a key still fails, but only when that key is
looked up.

Unlike decorrelation in DuckDB, which first collects the keys present on the
outer side, `KeyedLookup` computes the subquery for all keys. That is wasted
work when the outer side is small and the inner table is large. Choosing
between a plain `SubPlan`, `Memoize` and `KeyedLookup` by cost is the next
step.
