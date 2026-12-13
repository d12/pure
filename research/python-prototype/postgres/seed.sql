-- Deterministic seed rows for the Crux schema (no now(), no random()).
\set ON_ERROR_STOP on
INSERT INTO users (name, email, created_at, updated_at)
SELECT 'user ' || i, 'user' || i || '@example.test',
       timestamp '2026-01-01' + (i || ' minutes')::interval, timestamp '2026-01-01' + (i || ' minutes')::interval
FROM generate_series(1, 2000) i;
INSERT INTO gyms (name, url_slug, created_at, updated_at)
SELECT 'Gym ' || i, 'gym-' || i, timestamp '2026-01-01', timestamp '2026-01-01' FROM generate_series(1, 50) i;
INSERT INTO gym_walls (gym_id, name, created_at, updated_at)
SELECT (i % 50) + 1, 'Wall ' || i, timestamp '2026-01-02', timestamp '2026-01-02' FROM generate_series(1, 200) i;
INSERT INTO climbs (gym_id, poster_id, grade, name, created_at, updated_at)
SELECT (i % 50) + 1, (i * 7 % 2000) + 1, 'V' || (i % 10), 'Climb ' || i,
       timestamp '2026-02-01' + (i || ' minutes')::interval, timestamp '2026-02-01' + (i || ' minutes')::interval
FROM generate_series(1, 5000) i;
INSERT INTO climb_sessions (user_id, gym_id, date, created_at, updated_at)
SELECT (i % 2000) + 1, (i % 50) + 1, date '2026-03-01' + (i / 2000), timestamp '2026-03-01', timestamp '2026-03-01'
FROM generate_series(1, 5000) i;
INSERT INTO sends (user_id, climb_id, created_at, updated_at)
SELECT (i * 13 % 2000) + 1, (i * 31 % 5000) + 1,
       timestamp '2026-03-01' + (i || ' seconds')::interval, timestamp '2026-03-01' + (i || ' seconds')::interval
FROM generate_series(1, 50000) i;
ANALYZE;
