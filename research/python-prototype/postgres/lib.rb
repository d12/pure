# Shared helpers for the hermeticity experiments. Plain `pg`, no Rails.
require "pg"
require "digest"
require "json"

PGOPTS = { host: "127.0.0.1", port: (ENV["PGPORT"] || 5432).to_i, user: "rails", password: "password" }.freeze

def connect(db) = PG.connect(**PGOPTS, dbname: db)

def admin
  $admin ||= connect("postgres").tap { |c| c.exec("SET client_min_messages = warning") }
end

def ms
  t = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  yield
  ((Process.clock_gettime(Process::CLOCK_MONOTONIC) - t) * 1000).round(3)
end

def stats(xs)
  s = xs.sort
  { n: s.size, min: s.first.round(2), median: s[s.size / 2].round(2), p90: s[(s.size * 0.9).floor.clamp(0, s.size - 1)].round(2), max: s.last.round(2) }
end

def drop_db(name) = admin.exec("DROP DATABASE IF EXISTS #{name} WITH (FORCE)")

def clone_db(name, template, strategy: nil)
  drop_db(name)
  admin.exec("CREATE DATABASE #{name} TEMPLATE #{template}#{" STRATEGY #{strategy}" if strategy}")
end

def user_tables(c)
  c.exec("select tablename from pg_tables where schemaname='public' order by 1").column_values(0)
end

# Canonical, order-independent logical dump: every table's rows as text, sorted; plus every sequence's state.
def logical_dump(c, sequences: true)
  out = {}
  user_tables(c).each do |t|
    out[t] = c.exec(%(select t::text from "#{t}" t order by t::text collate "C")).column_values(0)
  end
  if sequences
    out["__sequences"] = c.exec("select sequencename || '=' || coalesce(last_value::text, 'unset') from pg_sequences order by 1").column_values(0)
  end
  out
end

# Run a block with a short-lived connection (a template database must have no sessions when cloned).
def with_db(db)
  c = connect(db)
  yield c
ensure
  c&.close
end

def digest(obj) = Digest::SHA256.hexdigest(JSON.generate(obj))[0, 16]

def diff_dumps(a, b)
  (a.keys | b.keys).reject { |k| a[k] == b[k] }
end

# A small test-like workload on the Crux schema.
SMALL_WORKLOAD = [
  "INSERT INTO users (name, email, created_at, updated_at) VALUES ('w', 'w@example.test', '2026-06-01', '2026-06-01') RETURNING id",
  "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('WG', 'wg', '2026-06-01', '2026-06-01') RETURNING id",
  "INSERT INTO climbs (gym_id, poster_id, grade, name, created_at, updated_at) SELECT (SELECT max(id) FROM gyms), (SELECT max(id) FROM users), 'V3', 'wc', '2026-06-01', '2026-06-01' RETURNING id",
  "INSERT INTO sends (user_id, climb_id, created_at, updated_at) SELECT (SELECT max(id) FROM users), (SELECT max(id) FROM climbs), '2026-06-01', '2026-06-01'",
  "INSERT INTO sends (user_id, climb_id, created_at, updated_at) SELECT (SELECT max(id) FROM users), (SELECT max(id) FROM climbs), '2026-06-02', '2026-06-02'",
  "UPDATE climbs SET name = 'renamed' WHERE id = (SELECT max(id) FROM climbs)",
  "SELECT count(*) FROM sends WHERE climb_id = (SELECT max(id) FROM climbs)",
  "SELECT u.name, count(s.id) FROM users u LEFT JOIN sends s ON s.user_id = u.id WHERE u.id = (SELECT max(id) FROM users) GROUP BY u.name",
  "DELETE FROM sends WHERE id = (SELECT max(id) FROM sends)",
].freeze

def run_small(c) = SMALL_WORKLOAD.each { |q| c.exec(q) }
