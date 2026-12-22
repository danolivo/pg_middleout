--
-- Costing of SubPlan memoization without force_memoize_subplan.
--
-- A correlated subquery is often keyed on a column of a grouped CTE or
-- subquery. Up to PostgreSQL 18 the core statistics lookup stops at a GROUP BY
-- with several grouping columns, so the number of distinct keys is unknown.
-- pg_middleout then traces such a column to the column it is taken from:
-- grouping does not change the set of values, so its number of distinct
-- values is an upper bound. Newer servers find these statistics themselves.
--
LOAD 'pg_middleout';
SET pg_middleout.memoize_subplan = 'on';
SET pg_middleout.force_memoize_subplan = 'off';
SET max_parallel_workers_per_gather = 0;

CREATE TABLE facts (cust int, region int, amount numeric);
INSERT INTO facts
  SELECT i, i % 7, i FROM generate_series(1, 3000) AS i;
VACUUM ANALYZE facts;

-- The key is a grouping column of a CTE grouped by two columns, with 7 values:
-- memoize.
EXPLAIN (COSTS OFF)
WITH t AS (SELECT cust, region, sum(amount) AS total
           FROM facts GROUP BY cust, region)
SELECT count(*) FROM t t1
WHERE t1.total > (SELECT avg(total) FROM t t2 WHERE t2.region = t1.region);

-- The same key taken from a grouped subquery in FROM: memoize.
EXPLAIN (COSTS OFF)
SELECT count(*)
FROM (SELECT cust, region, sum(amount) AS total
      FROM facts GROUP BY cust, region) t1
WHERE t1.total > (SELECT avg(amount) FROM facts f WHERE f.region = t1.region);

-- The key is an aggregate, not a column: its number of distinct values cannot
-- be traced, every call is assumed to bring a new key: no Memoize.
EXPLAIN (COSTS OFF)
WITH t AS (SELECT cust, region, sum(amount) AS total
           FROM facts GROUP BY cust, region)
SELECT count(*) FROM t t1
WHERE t1.cust > (SELECT count(*) FROM t t2 WHERE t2.total = t1.total);

-- Memoization must not change the result
WITH t AS (SELECT cust, region, sum(amount) AS total
           FROM facts GROUP BY cust, region)
SELECT count(*) FROM t t1
WHERE t1.total > (SELECT avg(total) FROM t t2 WHERE t2.region = t1.region);
SET pg_middleout.memoize_subplan = 'off';
WITH t AS (SELECT cust, region, sum(amount) AS total
           FROM facts GROUP BY cust, region)
SELECT count(*) FROM t t1
WHERE t1.total > (SELECT avg(total) FROM t t2 WHERE t2.region = t1.region);
RESET pg_middleout.memoize_subplan;

DROP TABLE facts;
