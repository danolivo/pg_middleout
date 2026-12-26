--
-- KeyedLookup: the scan/join part of a correlated subquery is executed once
-- and hashed by its correlation keys; the rest of the subquery runs per call
-- over the rows of the requested key.
--
-- Each explained case is followed by the executed one, as in the other tests.
--

LOAD 'pg_middleout';

-- Isolate KeyedLookup from Memoize
SET pg_middleout.memoize_subplan = 'off';
SET pg_middleout.force_keyed_lookup = 'on';
SET random_page_cost = 4.0;

CREATE TABLE kl_posts (id int, owner int, score int, tag text);
INSERT INTO kl_posts
  SELECT g, g % 4, g % 5, 't' || (g % 3) FROM generate_series(1, 12) g;
INSERT INTO kl_posts VALUES (NULL, 0, 0, NULL);

CREATE TABLE kl_comments (id int, postid int, bigpost bigint, tag text);
INSERT INTO kl_comments
  SELECT g, g % 8, g % 8, 't' || (g % 2) FROM generate_series(1, 40) g;
INSERT INTO kl_comments VALUES (100, NULL, NULL, NULL);
ANALYZE kl_posts, kl_comments;

-- Plain aggregate: a missing key gets count(*) over an empty input
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p ORDER BY p.id;

-- The source runs once
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p;

-- A grouped subquery has no row for a missing key
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT sum(c.id) FROM kl_comments c WHERE c.postid = p.id
              GROUP BY c.postid) AS s
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT sum(c.id) FROM kl_comments c WHERE c.postid = p.id
              GROUP BY c.postid) AS s
FROM kl_posts p ORDER BY p.id;

-- No aggregation: rows are returned as they are
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT c.tag FROM kl_comments c WHERE c.id = p.id) AS ctag
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT c.tag FROM kl_comments c WHERE c.id = p.id) AS ctag
FROM kl_posts p ORDER BY p.id;

-- An expression on the outer side is not a key
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT c.tag FROM kl_comments c WHERE c.id = p.id * 3)
FROM kl_posts p;

-- More than one row is an error only for a key that is asked for
SELECT p.id, (SELECT c.id FROM kl_comments c WHERE c.postid = p.id)
FROM kl_posts p WHERE p.id > 8 ORDER BY p.id;
SELECT p.id, (SELECT c.id FROM kl_comments c WHERE c.postid = p.id)
FROM kl_posts p WHERE p.id = 3;

-- EXISTS over groups: core can't turn it into a hashed SubPlan
EXPLAIN (COSTS OFF)
SELECT p.id FROM kl_posts p
WHERE EXISTS (SELECT 1 FROM kl_comments c WHERE c.postid = p.id AND c.id > 20
              GROUP BY c.tag HAVING count(*) > 2)
   OR p.owner = 0
ORDER BY p.id;
SELECT p.id FROM kl_posts p
WHERE EXISTS (SELECT 1 FROM kl_comments c WHERE c.postid = p.id AND c.id > 20
              GROUP BY c.tag HAVING count(*) > 2)
   OR p.owner = 0
ORDER BY p.id;

-- Correlated IN
EXPLAIN (COSTS OFF)
SELECT p.id FROM kl_posts p
WHERE p.score IN (SELECT c.id FROM kl_comments c WHERE c.postid = p.owner)
   OR p.id = 1
ORDER BY p.id;
SELECT p.id FROM kl_posts p
WHERE p.score IN (SELECT c.id FROM kl_comments c WHERE c.postid = p.owner)
   OR p.id = 1
ORDER BY p.id;

-- ARRAY keeps the order of the rows within a key
EXPLAIN (COSTS OFF)
SELECT p.id, ARRAY(SELECT c.id FROM kl_comments c WHERE c.postid = p.id
                   ORDER BY c.id DESC) AS ids
FROM kl_posts p ORDER BY p.id;
SELECT p.id, ARRAY(SELECT c.id FROM kl_comments c WHERE c.postid = p.id
                   ORDER BY c.id DESC) AS ids
FROM kl_posts p ORDER BY p.id;

-- Two keys, one of them an expression; the rest of WHERE stays in place
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id AND c.id % 4 = p.owner AND c.id > 5) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id AND c.id % 4 = p.owner AND c.id > 5) AS n
FROM kl_posts p ORDER BY p.id;

-- Cross-type key: bigint = integer
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT max(c.id) FROM kl_comments c WHERE c.bigpost = p.id) AS m
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT max(c.id) FROM kl_comments c WHERE c.bigpost = p.id) AS m
FROM kl_posts p ORDER BY p.id;

-- Text key
SELECT p.tag, (SELECT count(*) FROM kl_comments c WHERE c.tag = p.tag) AS n
FROM kl_posts p GROUP BY p.tag ORDER BY p.tag;

-- The upper part runs per call, so what it computes for other keys doesn't
-- matter: a NULL object key and a float overflow live in groups nobody asks
-- for.
INSERT INTO kl_comments VALUES (200, 50, 50, NULL), (201, 51, 51, 'x');
SELECT p.id, (SELECT json_object_agg(c.tag, c.id) FROM kl_comments c
              WHERE c.postid = p.id) AS j
FROM kl_posts p WHERE p.id < 3 ORDER BY p.id;
CREATE TABLE kl_floats (k int, v float8);
INSERT INTO kl_floats VALUES (1, 1.0), (2, 1e308), (2, 1e308);
EXPLAIN (COSTS OFF)
SELECT k, (SELECT sum(f.v) FROM kl_floats f WHERE f.k = o.k) AS s
FROM (VALUES (1), (3)) o(k);
SELECT k, (SELECT sum(f.v) FROM kl_floats f WHERE f.k = o.k) AS s
FROM (VALUES (1), (3)) o(k);
DROP TABLE kl_floats;
DELETE FROM kl_comments WHERE id IN (200, 201);

-- The parent's FROM item is a CTE the planner pulls up: the outer operand
-- becomes an expression over the parent's columns
EXPLAIN (COSTS OFF)
WITH rp AS (SELECT id + 1 AS next, owner FROM kl_posts)
SELECT rp.next, (SELECT count(*) FROM kl_comments c WHERE c.postid = rp.next)
FROM rp ORDER BY 1;
WITH rp AS (SELECT id + 1 AS next, owner FROM kl_posts)
SELECT rp.next, (SELECT count(*) FROM kl_comments c WHERE c.postid = rp.next)
FROM rp ORDER BY 1;

-- The upper part may reference the parent
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FILTER (WHERE c.id > p.score * 5)
              FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FILTER (WHERE c.id > p.score * 5)
              FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p ORDER BY p.id;

-- LIMIT, DISTINCT, window functions and SRFs work per key
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT c.id FROM kl_comments c WHERE c.postid = p.id
              ORDER BY c.id LIMIT 1 OFFSET 1) AS second
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT c.id FROM kl_comments c WHERE c.postid = p.id
              ORDER BY c.id LIMIT 1 OFFSET 1) AS second
FROM kl_posts p ORDER BY p.id;
SELECT p.id, ARRAY(SELECT DISTINCT c.tag FROM kl_comments c
                   WHERE c.postid = p.owner ORDER BY 1) AS tags
FROM kl_posts p WHERE p.id < 5 ORDER BY p.id;
SELECT p.id, ARRAY(SELECT row_number() OVER (ORDER BY c.id DESC)
                   FROM kl_comments c WHERE c.postid = p.id
                   ORDER BY c.id) AS rn
FROM kl_posts p WHERE p.id < 3 ORDER BY p.id;
SELECT p.id, ARRAY(SELECT generate_series(1, c.id % 3) FROM kl_comments c
                   WHERE c.postid = p.id ORDER BY 1) AS srf
FROM kl_posts p WHERE p.id < 3 ORDER BY p.id;

-- A plain aggregate with HAVING: no row for a key whose group is rejected
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id
              HAVING count(*) < 5) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id
              HAVING count(*) < 5) AS n
FROM kl_posts p ORDER BY p.id;

-- The target list is computed for the rows of the requested key only
SELECT p.id, (SELECT c.id + 1 FROM kl_comments c WHERE c.id = p.id) AS next
FROM kl_posts p ORDER BY p.id;

--
-- Not applied
--

-- A sublink inside the subquery would become a subplan with a later plan_id
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id
                AND c.id IN (SELECT id FROM kl_posts WHERE score = 1)) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id
                AND c.id IN (SELECT id FROM kl_posts WHERE score = 1)) AS n
FROM kl_posts p ORDER BY p.id;

-- A min/max aggregate in a FROM subquery: create_plan() adds InitPlans with
-- later plan_ids
CREATE INDEX kl_comments_id ON kl_comments (id);
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT x.m FROM (SELECT min(id) AS m FROM kl_comments) x
              WHERE x.m = p.id)
FROM kl_posts p;
SELECT p.id, (SELECT x.m FROM (SELECT min(id) AS m FROM kl_comments) x
              WHERE x.m = p.id) AS m
FROM kl_posts p WHERE p.id < 3 ORDER BY p.id;
DROP INDEX kl_comments_id;

-- Correlation by inequality
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid < p.id)
FROM kl_posts p;

-- Volatile functions
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id AND random() >= 0)
FROM kl_posts p;

-- References to the grandparent query
EXPLAIN (COSTS OFF)
SELECT p.id FROM kl_posts p
WHERE p.score = (SELECT max(q.score) FROM kl_posts q
                 WHERE q.owner = p.owner
                   AND EXISTS (SELECT 1 FROM kl_comments c
                               WHERE c.postid = q.id AND c.id = p.id));

--
-- Memory limit: once the table is full, half of the hash space after another
-- is evicted, and the keys there are served by the per-key fallback. The
-- numbers depend on the platform's allocator, so only check that the
-- fallback was used and that the results don't change.
--
CREATE TABLE kl_big (k int, v text);
INSERT INTO kl_big SELECT g % 300, repeat('x', 50) FROM generate_series(1, 6000) g;
ANALYZE kl_big;
CREATE FUNCTION kl_fallback_calls(query text) RETURNS bigint
LANGUAGE plpgsql AS $$
DECLARE
  plan json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, FORMAT JSON) '
          || query INTO plan;
  RETURN (SELECT coalesce(max((m[1])::bigint), 0)
          FROM regexp_matches(plan::text, '"Fallback Calls": ([0-9]+)', 'g') m);
END;
$$;
SET pg_middleout.keyed_lookup_mem_limit = '64kB';
SELECT kl_fallback_calls('SELECT g, (SELECT count(*) FROM kl_big b WHERE b.k = g)
                          FROM generate_series(1, 300) g') > 0 AS used_fallback;
SELECT sum(n), count(*) FILTER (WHERE n = 0)
FROM (SELECT g, (SELECT count(*) FROM kl_big b WHERE b.k = g) AS n
      FROM generate_series(1, 300) g) s;
RESET pg_middleout.keyed_lookup_mem_limit;
SELECT kl_fallback_calls('SELECT g, (SELECT count(*) FROM kl_big b WHERE b.k = g)
                          FROM generate_series(1, 300) g') AS fallback_calls;
SELECT sum(n), count(*) FILTER (WHERE n = 0)
FROM (SELECT g, (SELECT count(*) FROM kl_big b WHERE b.k = g) AS n
      FROM generate_series(1, 300) g) s;
DROP FUNCTION kl_fallback_calls(text);
DROP TABLE kl_big;

-- After 32 halvings nothing may stay, not even a key whose hash is 0.
-- hash_combine() with the initial 0 turns 0x61C88647 into 0, and hashtext()
-- gives that for 'k10980173765' on little-endian machines and for
-- 'k00762398098' on big-endian ones (hash_bytes() reads words in the native
-- byte order). Store rows of both, so one of them has hash 0 on any machine:
-- all rows must be evicted, and every lookup must go to the fallback.
CREATE TABLE kl_zero (k text, v text);
INSERT INTO kl_zero
  SELECT k, repeat('x', 50)
  FROM unnest(ARRAY['k10980173765', 'k00762398098']) k,
       generate_series(1, 1500);
ANALYZE kl_zero;
CREATE FUNCTION kl_lookup_stats(query text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE
  plan text;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, FORMAT JSON) '
          || query INTO plan;
  RETURN concat_ws(', ',
    'stored ' || substring(plan from '"Stored Rows": ([0-9]+)'),
    'kept ' || substring(plan from '"Kept Hash Space": "([^"]+)"'),
    'fallback calls ' || substring(plan from '"Fallback Calls": ([0-9]+)'));
END;
$$;
SET pg_middleout.keyed_lookup_mem_limit = '64kB';
SELECT kl_lookup_stats('SELECT v.g, (SELECT count(*) FROM kl_zero z WHERE z.k = v.g)
                        FROM (VALUES (''k10980173765''), (''k00762398098''),
                                     (''other'')) v(g)');
SELECT v.g, (SELECT count(*) FROM kl_zero z WHERE z.k = v.g) AS n
FROM (VALUES ('k10980173765'), ('k00762398098'), ('other')) v(g);
RESET pg_middleout.keyed_lookup_mem_limit;
DROP FUNCTION kl_lookup_stats(text);
DROP TABLE kl_zero;

--
-- With Memoize enabled, it goes first: KeyedLookup takes the SubPlans that
-- Memoize refuses. Repeated keys get Memoize, unique ones KeyedLookup.
--
SET pg_middleout.memoize_subplan = 'on';
CREATE TABLE kl_outer (id int, grp int);
CREATE TABLE kl_inner (k int, v int);
INSERT INTO kl_outer SELECT g, g % 3 FROM generate_series(1, 2000) g;
INSERT INTO kl_inner SELECT g % 2000, g FROM generate_series(1, 20000) g;
ANALYZE kl_outer, kl_inner;
EXPLAIN (COSTS OFF)
SELECT o.id,
       (SELECT count(*) FROM kl_inner i WHERE i.k = o.grp) AS by_group,
       (SELECT count(*) FROM kl_inner i WHERE i.k = o.id) AS by_id
FROM kl_outer o;
SELECT count(*), sum(by_group), sum(by_id)
FROM (SELECT o.id,
             (SELECT count(*) FROM kl_inner i WHERE i.k = o.grp) AS by_group,
             (SELECT count(*) FROM kl_inner i WHERE i.k = o.id) AS by_id
      FROM kl_outer o) s;
DROP TABLE kl_outer, kl_inner;

RESET pg_middleout.force_keyed_lookup;
RESET pg_middleout.memoize_subplan;
DROP TABLE kl_posts, kl_comments;
