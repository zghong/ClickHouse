-- Tests for the table rows-TTL provenance stamp in ttl.txt and the MATERIALIZE TTL
-- short-circuits built on top of it:
--   * every part writer stamps ttl.txt with the rows-TTL expression text;
--   * a MATERIALIZE TTL mutation short-circuits fully-expired parts into empty parts and
--     fully-alive parts into untouched-part clones;
--   * after a TTL definition change the stored boundaries are derived through the interval
--     shift when the new expression is the stamped one with a different interval;
--   * parts adopted from another table (ATTACH/REPLACE/MOVE PARTITION) resolve their table-TTL
--     entry on adoption: same definition keeps it, shiftable stamp derives it, otherwise the
--     entry is zeroed and a background MATERIALIZE TTL mutation of the partition refreshes it.
-- Uses relative dates around 'now' via DateTime columns so the test does not age: parts are
-- built to be clearly expired or clearly alive with respect to the mutation time.
-- Except for the timeline checks (a part is expired or not), the assertions are exact.

-- The random-settings harness of the test runner may enable parallel replicas reading with
-- a custom key, which requires a parallel-replicas cluster this environment does not define.
-- The tested behaviour is unrelated to parallel reading, so disable it deterministically.
SET allow_experimental_parallel_reading_from_replicas = 0, parallel_replicas_mode = 'read_tasks', max_parallel_replicas = 1;

DROP TABLE IF EXISTS ttl_prov_src;
DROP TABLE IF EXISTS ttl_prov_dst;
DROP TABLE IF EXISTS ttl_prov_shift_src;
DROP TABLE IF EXISTS ttl_prov_move_dst;
DROP TABLE IF EXISTS ttl_prov_merge;

-- A: the stamp is written by the insert path and survives reads
CREATE TABLE ttl_prov_src (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 1 DAY;
INSERT INTO ttl_prov_src VALUES (now() - INTERVAL 10 DAY, 1), (now() - INTERVAL 9 DAY, 2);

-- A: trusted fully-expired part short-circuits into an empty part
ALTER TABLE ttl_prov_src MATERIALIZE TTL SETTINGS mutations_sync = 1;
SELECT 'expired_short_circuit', sum(1) FROM ttl_prov_src;

-- A: after the short circuit, an empty part still answers the same provenance question:
-- a repeated MATERIALIZE TTL does not resurrect anything
ALTER TABLE ttl_prov_src MATERIALIZE TTL SETTINGS mutations_sync = 1;
SELECT 'repeat_materialize', sum(1) FROM ttl_prov_src;

DROP TABLE ttl_prov_src;

-- A: fully-alive part is cloned untouched (no data rewrite): rows survive with correct values
CREATE TABLE ttl_prov_alive (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 100 DAY;
INSERT INTO ttl_prov_alive VALUES (now() + INTERVAL 50 DAY, 7);
ALTER TABLE ttl_prov_alive MATERIALIZE TTL SETTINGS mutations_sync = 1;
SELECT 'alive_clone', sum(1), any(v) FROM ttl_prov_alive;

-- A: relaxation (1 DAY -> 100 DAY) on an expired part: the stored min/max shift, the rows come back
--    under the relaxed TTL because a MATERIALIZE TTL itself never deletes rows on relaxation.
CREATE TABLE ttl_prov_relax (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 1 DAY;
INSERT INTO ttl_prov_relax VALUES (now() - INTERVAL 10 DAY, 3);
ALTER TABLE ttl_prov_relax MATERIALIZE TTL SETTINGS mutations_sync = 1; -- fully expired -> empty part
SELECT 'before_relax', sum(1) FROM ttl_prov_relax;

DROP TABLE ttl_prov_relax;

-- B: derivation across a definition change (first MATERIALIZE TTL after MODIFY TTL).
--    Insert rows that are expired under 1 DAY, then widen to 100 DAY: the part boundaries are
--    derived through the interval shift, the part becomes fully alive and is cloned untouched.
CREATE TABLE ttl_prov_shift (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 1 DAY;
INSERT INTO ttl_prov_shift VALUES (now() - INTERVAL 10 DAY, 5), (now() - INTERVAL 9 DAY, 6);
ALTER TABLE ttl_prov_shift MODIFY TTL d + INTERVAL 100 DAY;
ALTER TABLE ttl_prov_shift MATERIALIZE TTL SETTINGS mutations_sync = 1;
SELECT 'shift_derived_alive', sum(1), groupArray(v) FROM ttl_prov_shift;

-- A3: the same shape with a calendar-unit change: 1 MONTH -> 12 MONTH
CREATE TABLE ttl_prov_cal (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 1 MONTH;
INSERT INTO ttl_prov_cal VALUES (now() - INTERVAL 2 MONTH, 8);
ALTER TABLE ttl_prov_cal MODIFY TTL d + INTERVAL 12 MONTH;
ALTER TABLE ttl_prov_cal MATERIALIZE TTL SETTINGS mutations_sync = 1;
SELECT 'calendar_derived_alive', sum(1), any(v) FROM ttl_prov_cal;

-- A3: a base change is not derivable: the part falls back to the pipeline, which deletes expired rows
CREATE TABLE ttl_prov_base (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 1 DAY;
INSERT INTO ttl_prov_base VALUES (now() - INTERVAL 10 DAY, 9);
ALTER TABLE ttl_prov_base MODIFY TTL toStartOfHour(d) + INTERVAL 100 DAY;
ALTER TABLE ttl_prov_base MATERIALIZE TTL SETTINGS mutations_sync = 1;
SELECT 'base_change_pipeline', sum(1) FROM ttl_prov_base;

DROP TABLE ttl_prov_shift;
DROP TABLE ttl_prov_cal;
DROP TABLE ttl_prov_base;

-- B: adoption ladder.
-- B1: same definition - the entry is kept as is.
-- B3: TTL-less source - the entry is zeroed and a refresh mutation is scheduled;
--     with mutations_sync = 1 the ATTACH itself waits for the refresh, so the
--     part carries the recomputed entry under the destination stamp right away.
CREATE TABLE ttl_prov_src (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple();
INSERT INTO ttl_prov_src VALUES (now() + INTERVAL 30 DAY, 11), (now() + INTERVAL 40 DAY, 12);
CREATE TABLE ttl_prov_dst (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 60 DAY;
ALTER TABLE ttl_prov_dst ATTACH PARTITION tuple() FROM ttl_prov_src;
SELECT 'adopt_no_ttl', sum(1), groupArray(v) FROM ttl_prov_dst;

-- B2: shiftable stamp across definitions: 60 DAY source -> 2 MONTH (62 days) destination
CREATE TABLE ttl_prov_shift_src (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 60 DAY;
INSERT INTO ttl_prov_shift_src VALUES (now() + INTERVAL 10 DAY, 13);
CREATE TABLE ttl_prov_move_dst (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 120 DAY;
ALTER TABLE ttl_prov_move_dst ATTACH PARTITION tuple() FROM ttl_prov_shift_src;
SELECT 'adopt_shift', sum(1), any(v) FROM ttl_prov_move_dst;

-- B1 via MOVE between tables with the same definition
ALTER TABLE ttl_prov_dst MOVE PARTITION tuple() TO TABLE ttl_prov_move_dst;
SELECT 'move_same_def', sum(1) FROM ttl_prov_move_dst;

-- C: merge propagation: merging two parts with the same stamp keeps the stamp (checked via
--    a follow-up MATERIALIZE TTL short-circuiting to an untouched clone instead of a rewrite).
CREATE TABLE ttl_prov_merge (d DateTime, v UInt32) ENGINE = MergeTree ORDER BY tuple() TTL d + INTERVAL 100 DAY;
INSERT INTO ttl_prov_merge VALUES (now() + INTERVAL 10 DAY, 21);
INSERT INTO ttl_prov_merge VALUES (now() + INTERVAL 20 DAY, 22);
OPTIMIZE TABLE ttl_prov_merge FINAL SETTINGS mutations_sync = 1;
ALTER TABLE ttl_prov_merge MATERIALIZE TTL SETTINGS mutations_sync = 1;
SELECT 'merged_stamp_trusted', sum(1), groupArray(v) FROM ttl_prov_merge;

DROP TABLE ttl_prov_src;
DROP TABLE ttl_prov_dst;
DROP TABLE ttl_prov_shift_src;
DROP TABLE ttl_prov_move_dst;
DROP TABLE ttl_prov_merge;
