--
-- How many times a SubPlan runs depends on where it sits in the plan: once per
-- row emitted for a target-list subplan, once per examined row for a qual, and
-- once more for every rescan of the inner side of a Nested Loop. The shapes
-- below are those of TPC-H Q17: each line refers to a part, and the subplan
-- computes an aggregate over all lines of the same part.
--
LOAD 'pg_middleout';
SET pg_middleout.memoize_subplan = 'on';
SET pg_middleout.force_memoize_subplan = 'off';
SET max_parallel_workers_per_gather = 0;

CREATE TABLE parts (id int PRIMARY KEY, kind int);
CREATE TABLE lines (pid int, qty int);
INSERT INTO parts SELECT i, i % 10 FROM generate_series(1, 1000) AS i;
INSERT INTO lines SELECT i % 1000 + 1, (i / 1000) % 50 FROM generate_series(1, 30000) AS i;
CREATE INDEX lines_pid_idx ON lines (pid) INCLUDE (qty);
VACUUM ANALYZE parts, lines;

-- A parameterised index scan of lines enforces the join clause holding the
-- SubPlan: it is not in baserestrictinfo or in any join's joinrestrictinfo,
-- but in the scan's ppi_clauses. 100 parts, 30 lines each: memoize.
SET enable_hashjoin = off;
SET enable_mergejoin = off;
EXPLAIN (COSTS OFF)
SELECT sum(l.qty) FROM parts p JOIN lines l ON l.pid = p.id
WHERE p.kind = 1
  AND l.qty < (SELECT 0.5 * avg(l2.qty) FROM lines l2 WHERE l2.pid = p.id);
RESET enable_hashjoin;
RESET enable_mergejoin;

-- The same clause as the Join Filter of a hash join: the subplan runs once
-- per joined row, not once: memoize.
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SET enable_indexonlyscan = off;
EXPLAIN (COSTS OFF)
SELECT sum(l.qty) FROM parts p JOIN lines l ON l.pid = p.id
WHERE p.kind = 1
  AND l.qty < (SELECT 0.5 * avg(l2.qty) FROM lines l2 WHERE l2.pid = p.id);
RESET enable_indexscan;
RESET enable_bitmapscan;
RESET enable_indexonlyscan;

-- The key is unique in the scanned table: every call brings a new key, no
-- Memoize.
EXPLAIN (COSTS OFF)
SELECT count(*) FROM parts p
WHERE p.kind < (SELECT count(*) FROM lines l WHERE l.pid = p.id);

-- A SubPlan in the argument of an aggregate runs once per input row of the
-- Aggregate, not once per row it emits: 30000 lines over 1000 parts, memoize.
EXPLAIN (COSTS OFF)
SELECT sum((SELECT p.kind FROM parts p WHERE p.id = l.pid)) FROM lines l;
SELECT sum((SELECT p.kind FROM parts p WHERE p.id = l.pid)) FROM lines l;

-- The same below a Sort by the aggregate: the Sort emits ten rows, but the
-- SubPlan still runs for each of the 30000 lines.
EXPLAIN (COSTS OFF)
SELECT l.pid % 10, sum((SELECT p.kind FROM parts p WHERE p.id = l.pid)) AS s
FROM lines l GROUP BY 1 ORDER BY 2;

-- The direct argument of an ordered-set aggregate runs once per group: ten
-- calls, ten keys, no Memoize.
EXPLAIN (COSTS OFF)
SELECT l.pid % 10 AS g,
       percentile_disc((SELECT p.kind / 10.0 FROM parts p WHERE p.id = l.pid % 10 + 1))
         WITHIN GROUP (ORDER BY l.qty)
FROM lines l GROUP BY l.pid % 10;

-- Direct arguments are evaluated when a group is finalized, before HAVING
-- filters it: 1000 groups, 500 keys, Memoize, although HAVING leaves a third.
ALTER TABLE lines ADD COLUMN half int;
UPDATE lines SET half = pid / 2;
CREATE STATISTICS lines_pid_half (ndistinct) ON pid, half FROM lines;
VACUUM ANALYZE lines;
EXPLAIN (COSTS OFF)
SELECT l.pid,
       percentile_disc((SELECT p.kind / 10.0 FROM parts p WHERE p.id = l.half))
         WITHIN GROUP (ORDER BY l.qty)
FROM lines l GROUP BY l.pid, l.half HAVING count(*) > 30;
ALTER TABLE lines DROP COLUMN half;
VACUUM ANALYZE lines;

-- Memoization must not change the result
SELECT sum(l.qty) FROM parts p JOIN lines l ON l.pid = p.id
WHERE p.kind = 1
  AND l.qty < (SELECT 0.5 * avg(l2.qty) FROM lines l2 WHERE l2.pid = p.id);
SET pg_middleout.memoize_subplan = 'off';
SELECT sum(l.qty) FROM parts p JOIN lines l ON l.pid = p.id
WHERE p.kind = 1
  AND l.qty < (SELECT 0.5 * avg(l2.qty) FROM lines l2 WHERE l2.pid = p.id);
RESET pg_middleout.memoize_subplan;

DROP TABLE lines, parts;
