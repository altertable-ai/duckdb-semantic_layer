-- Product analytics benchmark data: events, identities and identity merges in a local DuckLake, the events with their
-- identity resolved through the merges (pa.analytics.events, what the handwritten queries read), a semantic view over
-- the same tables and its identity_events_hourly materialization. The queries are in queries.sql.
-- Usage (from an empty directory, with a release build that has DuckLake):
--   SV_PA_EVENTS=10000000 duckdb -unsigned < benchmark/product_analytics/setup.sql
-- creates ./product_analytics.ducklake and ./product_analytics_data; the semantic view lives in the session, so
-- scripts/bench_product_analytics.py runs this file and then the queries in the same session.
-- SV_PA_EVENTS is the number of events (default 10,000,000), SV_PA_DAYS the days they span, ending on 2026-12-01 UTC
-- (default 90). There are events / 500 identities (each with two distinct ids, every 20th merged into another
-- identity) and events / 10 sessions of about 10 events within 30 minutes.
SET TimeZone = 'UTC';
SET VARIABLE events = COALESCE(TRY_CAST(getenv('SV_PA_EVENTS') AS BIGINT), 10000000);
SET VARIABLE days = COALESCE(TRY_CAST(getenv('SV_PA_DAYS') AS BIGINT), 90);
SET VARIABLE identities = GREATEST(getvariable('events') // 500, 10);
SET VARIABLE distinct_ids = 2 * getvariable('identities');
SET VARIABLE sessions = GREATEST(getvariable('events') // 10, 100);
SET VARIABLE first_day = TIMESTAMPTZ '2026-12-01 00:00:00+00' - to_days(getvariable('days')::INTEGER);

ATTACH 'ducklake:product_analytics.ducklake' AS pa (DATA_PATH 'product_analytics_data');
CREATE SCHEMA pa.analytics;

-- a session belongs to one distinct_id, starts at a random second of the span and lasts under 30 minutes; distinct_id
-- d belongs to identity d % identities; a session has one place
CREATE TABLE pa.main.events AS
SELECT uuid, session_start + to_seconds((hash(uuid * 3) % 1800)::BIGINT) AS "timestamp",
       ['$pageview', '$pageview', '$pageview', 'Clicked', 'Signed Up'][(hash(uuid * 5) % 5)::BIGINT + 1] AS event,
       'd' || did AS distinct_id, 'i' || (did % getvariable('identities')) AS identity_uuid, 's' || session AS session_id,
       ['FR', 'US', 'DE', 'GB', ''][(hash(session * 7) % 5)::BIGINT + 1] AS country,
       ['Paris', 'New York', 'Berlin', 'London', ''][(hash(session * 7) % 5)::BIGINT + 1] AS city
FROM (
  SELECT range AS uuid, range % getvariable('sessions') AS session,
         hash(range % getvariable('sessions')) % getvariable('distinct_ids') AS did,
         getvariable('first_day')
           + to_seconds((hash((range % getvariable('sessions')) * 11) % (getvariable('days') * 86400 - 1800))::BIGINT)
             AS session_start
  FROM range(getvariable('events')));

CREATE TABLE pa.main.identity_distinct_id_overrides AS
SELECT 'd' || range AS distinct_id,
       'i' || ((range + 1) % getvariable('identities')) AS identity_uuid,
       1::BIGINT AS version
FROM range(0, getvariable('distinct_ids'), 20);

-- an identity was created at a random time of the span: some are new in a range, most return to it
CREATE TABLE pa.main.identities AS
SELECT 'i' || range AS uuid, range % 3 = 0 AS is_identified,
       ['d' || range, 'd' || (range + getvariable('identities'))] AS distinct_ids,
       getvariable('first_day') + to_seconds((hash(range * 19) % (getvariable('days') * 86400))::BIGINT) AS created_at,
       json_object('email', 'user' || range || '@example.com') AS traits
FROM range(getvariable('identities'));

-- what the handwritten queries read: each event with its identity resolved through the merges
CREATE VIEW pa.analytics.events AS
SELECT events.* REPLACE (COALESCE(overrides.identity_uuid, events.identity_uuid) AS identity_uuid)
FROM pa.main.events AS events
LEFT JOIN (SELECT distinct_id, arg_max(identity_uuid, version) AS identity_uuid
           FROM pa.main.identity_distinct_id_overrides GROUP BY distinct_id) AS overrides USING (distinct_id);
CREATE VIEW pa.analytics.identities AS SELECT * FROM pa.main.identities;

CREATE SEMANTIC VIEW product_analytics
  TABLES (
    events     AS pa.main.events PRIMARY KEY (uuid) TIME ("timestamp"),
    overrides  AS (SELECT distinct_id, arg_max(identity_uuid, version) AS identity_uuid
                   FROM pa.main.identity_distinct_id_overrides GROUP BY distinct_id) PRIMARY KEY (distinct_id),
    identities AS pa.main.identities PRIMARY KEY (uuid))
  RELATIONSHIPS (
    events (distinct_id)            REFERENCES overrides,
    events (resolved_identity_uuid) REFERENCES identities)
  FACTS (
    PRIVATE events.resolved_identity_uuid AS COALESCE(overrides.identity_uuid, events.identity_uuid))
  DIMENSIONS (
    events.distinct_id        AS events.distinct_id,
    events.identity_uuid      AS events.identity_uuid,
    events.session_id         AS events.session_id,
    events.utc_hour           AS date_trunc('hour', timezone('UTC', events."timestamp")),
    events.utc_day            AS CAST(timezone('UTC', events."timestamp") AS DATE),
    identities.uuid           AS identities.uuid,
    identities.is_identified  AS identities.is_identified,
    identities.created_at     AS identities.created_at)
  METRICS (
    events.event_count    AS count(*),
    events.visits         AS count(DISTINCT nullif(events.session_id, '')),
    events.first_event_at AS min(events."timestamp"),
    events.last_event_at  AS max(events."timestamp"),
    events.last_country   AS arg_max(nullif(events.country, ''), events."timestamp"),
    events.last_city      AS arg_max(nullif(events.city, ''), events."timestamp"),
    events.people         AS count(DISTINCT identities.uuid));

.timer on
-- the sessions are stored, and the visits counted over them: a session spans at most two stored hours
ALTER SEMANTIC VIEW product_analytics ADD MATERIALIZATION identity_events_hourly IN pa
  AS DIMENSIONS events.distinct_id, events.identity_uuid, events.utc_hour, events.session_id
     METRICS events.event_count, events.first_event_at, events.last_event_at, events.last_country, events.last_city;
.timer off
