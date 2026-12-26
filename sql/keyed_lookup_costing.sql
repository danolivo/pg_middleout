--
-- Cost-based choice between the plain SubPlan, Memoize and KeyedLookup.
--
-- With pg_middleout.keyed_lookup on, a correlated SubPlan gets a KeyedLookup
-- when that is estimated to be cheaper than the plain SubPlan and than Memoize
-- by pg_middleout.keyed_lookup_margin times; otherwise Memoize and the plain
-- SubPlan compete as before. The cases below are far from the margin on
-- either side.
--

LOAD 'pg_middleout';
SET pg_middleout.memoize_subplan = 'on';
SET pg_middleout.force_memoize_subplan = 'off';
SET pg_middleout.force_keyed_lookup = 'off';
SET pg_middleout.keyed_lookup = 'on';
SET max_parallel_workers_per_gather = 0;
SET random_page_cost = 4.0;

-- 20 rows for each of 1000 keys, stored in key order: a probe by the index
-- reads one or two pages.
CREATE TABLE klc_ix (k int, v int);
INSERT INTO klc_ix SELECT g / 20, g FROM generate_series(0, 19999) g;
CREATE INDEX klc_ix_k ON klc_ix (k);
CREATE TABLE klc_noix AS SELECT * FROM klc_ix;

-- 400 outer rows: 40 distinct keys, or all distinct
CREATE TABLE klc_dup (id int, k int);
INSERT INTO klc_dup SELECT g, g % 40 FROM generate_series(1, 400) g;
CREATE TABLE klc_uniq (id int, k int);
INSERT INTO klc_uniq SELECT g, g FROM generate_series(1, 400) g;

-- A small dimension with an index, joined to a large fact without one
CREATE TABLE klc_dim (id int PRIMARY KEY, k int);
INSERT INTO klc_dim SELECT g, g % 1000 FROM generate_series(1, 2000) g;
CREATE INDEX klc_dim_k ON klc_dim (k);
CREATE TABLE klc_fact (did int, v int);
INSERT INTO klc_fact SELECT g % 2000 + 1, g FROM generate_series(1, 20000) g;
VACUUM ANALYZE klc_ix, klc_noix, klc_dup, klc_uniq, klc_dim, klc_fact;

-- Repeated keys, cheap probe by the index: Memoize
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_ix i WHERE i.k = o.k) FROM klc_dup o;

-- Unique keys, cheap probe by the index: the plain SubPlan
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_ix i WHERE i.k = o.k) FROM klc_uniq o;

-- Repeated keys, every probe a full scan: KeyedLookup
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) FROM klc_dup o;

-- Unique keys, every probe a full scan: KeyedLookup
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) FROM klc_uniq o;

-- The key goes through an index on the small table, but every probe reads
-- the large one in full: KeyedLookup
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(f.v) FROM klc_dim d JOIN klc_fact f ON f.did = d.id
              WHERE d.k = o.k)
FROM klc_uniq o;

-- A LIMIT above the scan: the plain SubPlan stops at the first row of its
-- key, and a KeyedLookup call costs only its share of a lookup. Repeated keys
-- and an early stop leave Memoize ahead; with ORDER BY every call reads all
-- rows of its key, KeyedLookup.
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT i.v FROM klc_noix i WHERE i.k = o.k LIMIT 1) FROM klc_dup o;
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT i.v FROM klc_noix i WHERE i.k = o.k ORDER BY i.v LIMIT 1)
FROM klc_uniq o;

-- The same result either way
SELECT sum(x) FROM (
  SELECT (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) x FROM klc_dup o) t;
SELECT sum(x) FROM (
  SELECT (SELECT sum(f.v) FROM klc_dim d JOIN klc_fact f ON f.did = d.id
          WHERE d.k = o.k) x
  FROM klc_uniq o) t;
SET pg_middleout.keyed_lookup = 'off';
SELECT sum(x) FROM (
  SELECT (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) x FROM klc_dup o) t;
SELECT sum(x) FROM (
  SELECT (SELECT sum(f.v) FROM klc_dim d JOIN klc_fact f ON f.did = d.id
          WHERE d.k = o.k) x
  FROM klc_uniq o) t;
SET pg_middleout.keyed_lookup = 'on';

-- A table far above the memory limit would send almost every call to the
-- fallback: Memoize for repeated keys, the plain SubPlan for unique ones
SET pg_middleout.keyed_lookup_mem_limit = 64;
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) FROM klc_dup o;
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) FROM klc_uniq o;
RESET pg_middleout.keyed_lookup_mem_limit;

-- A forced Memoize is not compared with anything
SET pg_middleout.force_memoize_subplan = 'on';
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) FROM klc_dup o;
RESET pg_middleout.force_memoize_subplan;

-- With KeyedLookup forced, Memoize still goes first and KeyedLookup takes
-- what it leaves, whatever the costs
SET pg_middleout.force_keyed_lookup = 'on';
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_ix i WHERE i.k = o.k) FROM klc_dup o;
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_ix i WHERE i.k = o.k) FROM klc_uniq o;
RESET pg_middleout.force_keyed_lookup;

-- A large margin leaves the full-scan case to Memoize
SET pg_middleout.keyed_lookup_margin = 1000000;
EXPLAIN (COSTS OFF)
SELECT o.id, (SELECT sum(i.v) FROM klc_noix i WHERE i.k = o.k) FROM klc_dup o;
RESET pg_middleout.keyed_lookup_margin;

-- The SubPlan runs in the leader, but its build may use parallel workers
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
EXPLAIN (COSTS OFF)
SELECT count(*) FROM klc_fact f
WHERE f.v > (SELECT sum(i.v) FROM klc_noix i WHERE i.k = f.did);
SELECT count(*) FROM klc_fact f
WHERE f.v > (SELECT sum(i.v) FROM klc_noix i WHERE i.k = f.did);
RESET max_parallel_workers_per_gather;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
SET pg_middleout.keyed_lookup = 'off';
SELECT count(*) FROM klc_fact f
WHERE f.v > (SELECT sum(i.v) FROM klc_noix i WHERE i.k = f.did);
RESET pg_middleout.keyed_lookup;

DROP TABLE klc_ix, klc_noix, klc_dup, klc_uniq, klc_dim, klc_fact;
