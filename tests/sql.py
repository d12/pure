#!/usr/bin/env python3
"""pure sql against Postgres: the same generated rows in both, and every query below must give the same rows (docs/sql.md):
  python3 tests/sql.py postgresql://USER:PASSWORD@localhost/postgres [--rows N] [--keep DIR] [--only TEXT] [--file QUERIES]
The URL's user makes and drops the scratch database pure_sql_test.  --file: more queries, separated by lines "--"."""
import argparse, concurrent.futures, json, os, re, shutil, subprocess, sys, tempfile, time
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("url"); ap.add_argument("--rows", type=int, default=3000); ap.add_argument("--keep"); ap.add_argument("--only"); ap.add_argument("--file")
A = ap.parse_args()
NAME = "pure_sql_test"
URL = A.url.rsplit("/", 1)[0] + "/" + NAME
SCHEMA = '''ActiveRecord::Schema[8.1].define(version: 1) do
  create_table "gyms", force: :cascade do |t|
    t.string "name", null: false
    t.string "country", limit: 2
    t.boolean "commercial", default: false, null: false
    t.boolean "seen"
    t.bigint "owner_id"
    t.jsonb "settings", default: {}, null: false
    t.string "colors", default: [], array: true
    t.decimal "price", precision: 8, scale: 2
    t.decimal "ratio"
    t.float "lat"
    t.date "opened"
    t.string "token", null: false
    t.datetime "created_at", null: false
    t.index ["token"], name: "tok", unique: true
    t.index ["owner_id"], name: "own"
  end
  create_table "users", force: :cascade do |t|
    t.string "email", null: false
    t.string "first_name"
    t.integer "height"
    t.uuid "uid"
    t.string "password_digest"
    t.datetime "last_seen"
    t.datetime "created_at", null: false
    t.index ["email"], name: "mail", unique: true
    t.index ["created_at"], name: "made"
  end
  create_table "climbs", force: :cascade do |t|
    t.bigint "gym_id", null: false
    t.bigint "setter_id"
    t.string "name"
    t.integer "grade", null: false
    t.datetime "archived_at"
    t.datetime "created_at", null: false
    t.index ["gym_id", "grade"], name: "gg"
  end
  create_table "ascents", force: :cascade do |t|
    t.bigint "user_id", null: false
    t.bigint "climb_id", null: false
    t.integer "attempts", default: 1, null: false
    t.string "kind", null: false
    t.jsonb "meta"
    t.datetime "created_at", null: false
    t.index ["user_id", "created_at"], name: "uc"
    t.index ["climb_id"], name: "cl"
    t.index ["created_at"], name: "at_"
  end
  create_table "gyms_users", id: false, force: :cascade do |t|
    t.bigint "gym_id", null: false
    t.bigint "user_id", null: false
    t.index ["gym_id", "user_id"], name: "gu", unique: true
  end
end
'''
TYPES = {"string": "varchar", "text": "text", "boolean": "boolean", "bigint": "bigint", "integer": "integer", "jsonb": "jsonb", "float": "float8", "uuid": "uuid", "date": "date", "datetime": "timestamp(6)", "decimal": "numeric"}
N = A.rows
G, U, C = max(N // 60, 40), max(N // 10, 60), max(N // 5, 100)
H = lambda s, m: f"(('x' || substr(md5(n::text || '{s}'), 1, 7))::bit(28)::int % {m})"  # generated, and the same every time
FILL = f"""
insert into gyms select n, (array['Rock','Bloc','Höhle','Crimp & Co','The Wall','boulder bar',E'Tab\\tNew\\nLine','100% Bloc'])[1 + {H('a', 8)}] || ' ' || {H('b', 30)}, case when {H('c', 6)} = 0 then null else (array['CA','US','DE','JP'])[1 + {H('d', 4)}] end,
  {H('e', 3)} = 0, case {H('f', 3)} when 0 then null when 1 then true else false end, case when {H('g', 5)} = 0 then null else 1 + {H('h', U)} end,
  case when {H('i', 4)} = 0 then '{{}}' else jsonb_build_object('theme', (array['dark','light'])[1 + {H('j', 2)}], 'n', {H('k', 50)}, 'tags', jsonb_build_array('a', {H('l', 4)}, null), 'plan', jsonb_build_object('name', 'pro', 'seats', {H('m', 9)})) end,
  case {H('n', 4)} when 0 then null when 1 then '{{}}' else array['red', 'c' || {H('o', 3)}, 'with, comma'] end, case when {H('p', 4)} = 0 then null else ({H('q', 20000)} - 5000) / 100.0 end, case when {H('r', 4)} = 0 then null else {H('s', 100000)} / 1000.0 end,
  case when {H('t', 5)} = 0 then null else {H('u', 1800000)} / 10000.0 - 90 end, case when {H('v', 4)} = 0 then null else date '2015-01-01' + {H('w', 4000)} end, 'tok' || n, timestamp '2024-01-01' + {H('x', 60000000)} * interval '1 second' from generate_series(1, {G}) n;
insert into users select n * 2, 'u' || n || '@example.com', case when {H('a', 7)} = 0 then null else (array['Ann','Bob','Zoë','łukasz','李','ann'])[1 + {H('b', 6)}] end, case when {H('c', 3)} = 0 then null else 140 + {H('d', 60)} end, case when {H('e', 2)} = 0 then null else md5(n::text)::uuid end,
  'secret' || n, case when {H('f', 3)} = 0 then null else timestamp '2025-01-01' + {H('g', 30000000)} * interval '1.001 second' end, timestamp '2023-06-01' + {H('h', 80000000)} * interval '1 second' from generate_series(1, {U}) n;
insert into climbs select n, 1 + {H('a', G)}, case when {H('b', 4)} = 0 then null else 2 * (1 + {H('c', U)}) end, case when {H('d', 9)} = 0 then null when {H('d', 9)} = 1 then 'x_y%z' else 'Climb ' || {H('e', 200)} end, {H('f', 17)}, case when {H('g', 3)} = 0 then timestamp '2025-05-05' + {H('h', 9999)} * interval '1 minute' end, timestamp '2024-06-01' + {H('i', 40000000)} * interval '1 second' from generate_series(1, {C}) n;
insert into ascents select n, 2 * (1 + {H('a', U)}), 1 + {H('b', C + 20)}, 1 + {H('c', 9)}, (array['flash','send','attempt'])[1 + {H('d', 3)}], case when {H('e', 3)} = 0 then null else jsonb_build_object('angle', {H('f', 8)} * 5, 'note', 'n' || {H('g', 40)}) end, timestamp '2025-01-01' + {H('h', 31000000)} * interval '1.007 second' from generate_series(1, {N}) n;
insert into gyms_users select distinct 1 + {H('a', G)}, 2 * (1 + {H('b', U)}) from generate_series(1, {U * 2}) n;
"""
# a query a line; "= " also compares the order of the rows
QUERIES = r"""
= select 1, -2.50, 'a''b', null, true, 1.0/3, 7/2, -7/2, -7%3, 2^10, 10/4.0, 1e3, .5
select count(*) from ascents
select count(*), count(country), count(distinct country), min(name), max(name), sum(price), avg(price), avg(id) from gyms
select sum(lat), avg(lat) from gyms
= select * from gyms order by id
= select id, email, first_name, height, uid, last_seen, created_at from users order by id
= select * from climbs order by id limit 50
= select * from ascents order by id desc limit 50
select * from gyms_users
select kind, count(*) c, avg(attempts), sum(attempts), round(avg(attempts), 2), max(created_at) from ascents group by kind
select kind, count(*) from ascents group by 1 having count(*) > 900 order by 2 desc
= select date_trunc('month', created_at) m, count(*), count(distinct user_id) from ascents group by 1 order by 1
= select date_trunc('week', created_at)::date as wk, count(*) from ascents where created_at >= '2025-03-01' and created_at < '2025-06-01' group by wk order by wk
select g.name, count(*) from gyms g join climbs c on c.gym_id = g.id join ascents a on a.climb_id = c.id where g.commercial and c.archived_at is null group by g.id, g.name
select g.id, g.name, count(c.id) from gyms g left join climbs c on c.gym_id = g.id and c.grade > 12 group by g.id
= select u.first_name, u.id, count(a.id) n from users u left join ascents a on a.user_id = u.id group by u.id order by n desc, u.id limit 20
select u.id from users u where not exists (select 1 from ascents a where a.user_id = u.id)
select u.id from users u where exists (select 1 from ascents a where a.user_id = u.id and a.kind = 'flash' and a.attempts = 1)
select id from climbs where gym_id in (select id from gyms where country = 'CA' and commercial)
select id from climbs where gym_id not in (select id from gyms where commercial)
select id from gyms where owner_id not in (select owner_id from gyms where id < 5)
select id from climbs where setter_id not in (select u.id from users u where u.height is null)
= select id, (select count(*) from climbs c where c.gym_id = g.id) n, (select max(a.created_at) from ascents a join climbs c on c.id = a.climb_id where c.gym_id = g.id) last from gyms g order by n desc, id limit 15
= with weekly as (select date_trunc('week', created_at) w, count(*) n from ascents group by 1), t as (select w, n, lag(n) over (order by w) p from weekly) select w, n, p, round(100.0 * (n - p) / nullif(p, 0), 1) pct from t order by w
= select id, kind, row_number() over (partition by user_id order by created_at, id) rn, rank() over (partition by user_id order by attempts) rk, dense_rank() over (partition by user_id order by attempts) dr from ascents order by id limit 300
= select id, sum(attempts) over (order by id) run, avg(attempts) over (order by id rows between 2 preceding and current row) mv, first_value(kind) over (partition by climb_id order by id) f, last_value(id) over (partition by climb_id) l, count(*) over () total from ascents order by id limit 200
= select id, ntile(4) over (order by id), percent_rank() over (order by grade), cume_dist() over (order by grade), lead(id, 2, -1) over (order by id), nth_value(id, 3) over (order by id) from climbs order by id
select * from (select a.*, row_number() over (partition by user_id order by id desc) rn from ascents a) x where rn = 1
select distinct country, commercial from gyms
= select distinct on (user_id) user_id, id, kind from ascents order by user_id, created_at desc, id
= select distinct country from gyms order by country
= select distinct country from gyms order by country desc nulls last
= select country, price from gyms order by country nulls first, price desc, id
select country, seen from gyms where seen is not true
select id from gyms where seen
select id from gyms where not seen or seen is null
select id from gyms where seen is distinct from true
select id from gyms where country is null and price is not null
select id, coalesce(country, 'none'), coalesce(price, 0), nullif(country, 'CA') from gyms
select id from gyms where price > 10 and price <= 99.5
select id from gyms where price = 12.5 or price between 20 and 21.255
select id, price * 1.13, price / 3, round(price, 1), price::int, price::text, ceil(price), floor(price), trunc(price, 1), abs(price), -price from gyms
select id, ratio, ratio / 7, ratio + 1, round(ratio) from gyms
select id, lat, lat * 2, lat::numeric, round(lat::numeric, 3), lat::int, floor(lat), sqrt(abs(lat)) from gyms
select id, name from gyms where name ilike '%BLOC%'
select id, name from gyms where name like 'H_hle %'
select id, name from gyms where name like '100\% %' or name not like '%o%'
select id, name from climbs where name = 'x_y%z' or name ~ '^Climb 1[0-9]$' or name ~* 'climb 2.$'
select id from climbs where name ilike any (array['climb 1%', 'climb 2'])
select id, settings->>'theme', settings->'n', (settings->>'n')::int + 1, settings->'plan'->>'name', settings #>> '{plan,seats}', settings->'tags'->1, settings->'tags'->>2, settings ? 'theme' from gyms
select id from gyms where settings @> '{"theme":"dark"}' and (settings->'plan'->>'seats')::int >= 5
select settings->>'theme' t, count(*) from gyms group by 1
select id from gyms where settings = '{}' or settings->>'theme' is null
select t.value, count(*) from gyms g, jsonb_array_elements_text(g.settings->'tags') t group by 1
select e.key, count(*), min(e.value::text) from gyms g cross join lateral jsonb_each(settings) e group by e.key
select k, count(*) from gyms, jsonb_object_keys(settings) k group by k
select id, colors, array_length(colors, 1), colors[2], 'red' = any(colors), cardinality(colors) from gyms
select c, count(*) from gyms, unnest(colors) c group by c
select id, unnest(colors) from gyms
select unnest(colors) c, count(*) from gyms group by 1
select id from gyms where colors && array['c1','c2']::varchar[] and colors @> array['red']::varchar[]
= select n, t.x from generate_series(1, 5) n left join (values (1, 'one'), (3, 'three')) t(k, x) on t.k = n order by n
= select d::date, count(a.id) from generate_series('2025-02-01'::timestamp, '2025-02-20', interval '1 day') d left join ascents a on a.created_at >= d and a.created_at < d + interval '1 day' group by d order by d
select u.id, l.id, l.kind from users u cross join lateral (select id, kind from ascents a where a.user_id = u.id order by created_at desc, id limit 2) l
select g.id, x.n from gyms g left join lateral (select count(*) n from climbs c where c.gym_id = g.id having count(*) > 12) x on true
select id from users union select id from gyms
select id from users where id < 100 union all select id from gyms where id < 50
select id from users intersect select id from gyms
select id from gyms except select id from users
= select 'users' t, count(*) from users union all select 'gyms', count(*) from gyms union all select 'climbs', count(*) from climbs order by 2 desc, 1
select a.id, b.id from climbs a full join (select * from climbs where id % 3 = 0) b on a.id = b.id + 1 where a.id < 60 or a.id is null
select a.id, b.id from (select * from gyms where id < 10) a right join (select * from gyms where id between 5 and 15) b on a.id = b.id
select g.id, c.id, u.id from gyms g left join climbs c on c.gym_id = g.id left join users u on u.id = c.setter_id where g.id < 6
select g.id, c.id, u.id from gyms g left join climbs c on c.gym_id = g.id left join users u on u.id = c.setter_id where u.height > 180
select count(*) from ascents a left join climbs c on c.id = a.climb_id where c.id is null
select count(*) from users u join gyms g on g.owner_id = u.id join gyms_users gu on gu.gym_id = g.id and gu.user_id <> u.id
select count(*) from climbs a join climbs b using (gym_id, grade) where a.id < b.id
= select * from gyms_users gu join climbs c using (gym_id) order by gym_id, user_id, c.id limit 30
select count(*) from ascents a, climbs c, gyms g where a.climb_id = c.id and c.gym_id = g.id and g.country in ('DE', 'JP')
select id from ascents where user_id = 14 and created_at > '2025-06-01'
select id from ascents where user_id in (4, 6, 8, 8) and kind <> 'send'
select id from ascents where user_id = any(array[10, 12]) or id = 5
select id from ascents where created_at between '2025-04-01' and '2025-04-05 12:00'
select id from ascents where created_at::date = '2025-04-02'
select id from climbs where gym_id = 7 and grade >= 5 and grade < 9.5
select id from climbs where gym_id = 7 and grade in (3, 4, 5)
select email from users where email = 'u17@example.com' or lower(email) like 'u3%'
select email from users where email in ('u1@example.com', 'u2@example.com', 'nope')
select id, first_name, length(first_name), upper(first_name), lower(first_name), initcap(first_name), left(first_name, 2), reverse(first_name), md5(first_name), octet_length(first_name) from users
select split_part(email, '@', 1), substring(email from 2 for 3), position('@' in email), replace(email, 'example', 'x'), email || '!' || id, lpad(id::text, 6, '0'), concat(first_name, '-', height), concat_ws('/', first_name, height, email) from users
select regexp_replace(name, '[0-9]+', '#', 'g'), substring(name from '[0-9]+'), regexp_match(name, '([a-z]+) ([0-9])'), trim(name), string_to_array(name, ' ') from climbs
select height, count(*), array_agg(id order by id desc), string_agg(first_name, ',' order by first_name, id), jsonb_agg(id order by id) from users group by height
select jsonb_object_agg(id, name) from climbs where id < 20
select json_build_object('id', id, 'n', name, 's', settings, 'at', created_at, 'p', price, 'c', colors) from gyms
select count(*) filter (where kind = 'flash') f, count(*) filter (where attempts > 3), sum(attempts) filter (where kind = 'send'), bool_and(attempts > 0), bool_or(attempts > 8) from ascents
select percentile_cont(0.5) within group (order by attempts), percentile_disc(0.9) within group (order by attempts), mode() within group (order by kind) from ascents
select percentile_cont(0.5) within group (order by last_seen - created_at) from users
select kind, round(stddev(attempts), 4), round(variance(attempts), 4), round(stddev_pop(attempts), 4) from ascents group by kind
select id, extract(year from created_at), extract(dow from created_at), extract(epoch from created_at), extract(week from created_at), date_part('hour', created_at), extract(isodow from created_at), extract(quarter from opened), extract(doy from opened) from gyms
select id, to_char(created_at, 'YYYY-MM-DD HH24:MI'), to_char(created_at, 'Mon DD, YYYY'), to_char(created_at, 'IYYY-IW Day'), to_char(price, 'FM999,999.00') from gyms
select id, created_at + interval '1 month', created_at - interval '3 days 2 hours', opened + 7, opened - date '2020-01-01', opened + interval '1 year', age(created_at, '2024-01-01'), created_at - '2024-02-01'::timestamp, created_at::date, created_at::time from gyms
select id, created_at at time zone 'UTC' at time zone 'America/Toronto', date_trunc('day', created_at at time zone 'UTC' at time zone 'Europe/Berlin') from ascents where id < 200
select last_seen - created_at, extract(epoch from last_seen - created_at) / 86400 from users
select date_trunc('hour', avg(last_seen - created_at)) from users
= select width_bucket(attempts, 1, 10, 3), count(*) from ascents group by 1 order by 1
select case when grade < 4 then 'easy' when grade < 10 then 'mid' else 'hard' end b, count(*) from climbs group by 1
select case kind when 'flash' then 1 when 'send' then 2 end, count(*) from ascents group by 1
select greatest(height, 150), least(height, 150, null) from users
select meta->>'angle' a, count(*), avg((meta->>'angle')::numeric) from ascents where meta is not null group by 1
select (a.created_at - lag(a.created_at) over (partition by user_id order by created_at, id)) gap from ascents a
select user_id, count(*) n, max(count(*)) over () from ascents group by user_id having count(*) >= 5
= select user_id, count(*) n, rank() over (order by count(*) desc) from ascents group by user_id order by n desc, user_id limit 10
select sum(n) from (select count(*) n from ascents group by user_id having count(*) > 10) t
select t.n, count(*) from (select user_id, count(*) n from ascents group by 1) t group by t.n
with a as (select * from ascents where kind = 'flash'), b as (select user_id, count(*) n from a group by 1) select count(*), max(b.n) from a join b on a.user_id = b.user_id
select row_to_json(t) from (select id, name from climbs where id < 5) t
select to_jsonb(c)->>'name' from climbs c where id < 9
select (id, grade) in ((1, 2), (2, 3)) from climbs where id < 5
select id from climbs where (gym_id, grade) = (3, 4)
select count(*) from climbs where created_at > (select avg(extract(epoch from created_at)) * interval '1 second' + '1970-01-01'::timestamp from climbs)
select g.id, (select string_agg(x.kind, ',' order by x.kind) from (select distinct kind from ascents a join climbs c on c.id = a.climb_id where c.gym_id = g.id) x) from gyms g
select array(select id from climbs where gym_id = 2 order by id), exists(select 1 from gyms where id = -1), (select id from gyms where id = -1)
= select id from ascents order by created_at desc, id limit 7 offset 5
= select id from climbs order by gym_id, grade desc, id limit 40
= select upper(name) n, id from climbs order by n nulls first, id limit 40
= select * from (values (1, 'a'), (2, null)) v(x, y) order by x
= values (1, 'a'), (3, 'c') order by 1 desc
select count(*) from users where uid is not null and uid = md5('5')::uuid
select 'x' where false
select count(*), sum(id), max(id), string_agg(name, ',') from gyms where false
select kind, count(*) from ascents where false group by kind
select '2025-01-31'::date + interval '1 month', '1 day 02:03:04'::interval * 2, interval '90 minutes', '2024-02-29'::date - 365, justify_days(interval '65 days')
select 0.1::float8 + 0.2, 1/3.0::float8, 1e20::float8, 12345678901234567890, 5::numeric(6,2), 2.5::int, 3.5::int, (-2.5)::int, round(2.5), round(-2.5), 'abc' < 'abd', 'a' || 1
select null = null, null is null, not null::boolean, null or true, null and false, 1 in (2, null), 1 not in (2, 3)
select count(*) from ascents a where a.created_at >= date_trunc('month', timestamp '2025-08-17') and a.created_at < date_trunc('month', timestamp '2025-08-17') + interval '1 month'
select count(distinct (user_id, climb_id)::text) from ascents where id < 0
select t.table_name from information_schema.tables t where t.table_name = 'gyms' and table_schema = 'public'
select column_name, data_type from information_schema.columns where table_name = 'ascents' and column_name <> 'kind'
""".strip().split("\n")
# both must refuse
ERRORS = r"""
select nope from gyms
select * from nope
select name, count(*) from gyms
select id from gyms group by country
select 1/0
select id from gyms g join climbs c on c.gym_id = g.id
select 'x'::int
select sum(name) from gyms
select * from gyms where name
select * from gyms where count(*) > 1
select id from gyms where id = 'abc'
select (select id from gyms)
select foo(1)
select id from gyms union select id, name from climbs
select 'a' + 1.5 from gyms
select id from gyms order by 3
select 2147483647 + 1
select '2025-02-30'::date
select name from gyms where price = 'abc'
""".strip().split("\n")

# only Postgres would run these
WRITES = ["insert into gyms(id) values (1)", "delete from gyms", "select 1; select 2", "with x as (delete from gyms returning id) select * from x", "select * from gyms for update", "update gyms set name = ''", "drop table gyms", "copy gyms to stdout", "select pg_sleep(1)", "select password_digest from users", "select u.password_digest from users u", "select lo_import('/etc/passwd')", "select pg_read_file('/etc/passwd')"]


def run(*a, ok=True, **k):
    p = subprocess.run(a, cwd=ROOT, capture_output=True, text=True, env={**os.environ, "DATABASE_URL": URL}, **k)
    if ok:
        assert p.returncode == 0, f"{a}\n{p.stdout[-3000:]}{p.stderr[-3000:]}"
    return p


psql = lambda q, url=URL, ok=True: run("psql", url, "-qAtX", "-v", "ON_ERROR_STOP=1", input=q, ok=ok)


def cell(x):
    if x in ("true", "false"):
        return x[0]
    if x[:1] in "{[" and x[-1:] in "}]":  # json: compared as a value
        try:
            return json.dumps(json.loads(x.replace("\\\\", "\\")), sort_keys=True)
        except ValueError:
            return x
    return x


def rows(out):
    return [[cell(c) for c in l.split("\t")] for l in out.split("\n")[:-1]]


d = A.keep or tempfile.mkdtemp()
if not (A.keep and os.path.exists(d + "/db/data")):
    os.makedirs(d, exist_ok=True)
    open(d + "/schema.rb", "w").write(SCHEMA)
    psql(f"drop database if exists {NAME};", A.url)
    psql(f"create database {NAME} template template0 lc_collate 'C' lc_ctype 'C.UTF-8' encoding 'UTF8';", A.url)
    sys.path.insert(0, ROOT + "/tools")
    import railsschema
    for t in railsschema.parse(d + "/schema.rb"):
        cols = (["id bigserial primary key"] if t["id"] else []) + [f'"{c["name"]}" ' + ("numeric(8,2)" if c["scale"] else TYPES[c["type"]]) + ("[]" if c["array"] else "") + ("" if c["null"] else " not null") for c in t["cols"]]
        psql(f'create table "{t["name"]}" ({", ".join(cols)});' + "".join(f'create {"unique " if i["unique"] else ""}index on "{t["name"]}" ({", ".join(i["cols"])});' for i in t["idx"]))
    psql(FILL + "update ascents set created_at = date_trunc('milliseconds', created_at); update users set last_seen = date_trunc('milliseconds', last_seen); analyze;")
    run("python3", "tools/railsschema.py", d + "/schema.rb", "-o", d + "/app")
    open(d + "/hide", "w").write("users.password_digest  # a secret\n")
    open(d + "/k", "w").write("5b" * 32)
    libs = " ".join(f"lib/{x}.pure" for x in ("bytes", "codec", "time", "table", "pgcopy", "lockbox"))
    run("python3", "tools/pgmove.py", "export", d + "/e", "--sql", d + "/app.export.sql")
    run("python3", "tools/pgmove.py", "load", d + "/e", "--db", d + "/db", "--app", f"{libs} {d}/app.pure {d}/app.move.pure", "--key", f"lockbox={d}/k", "--key", f"fields={d}/k")


def pure(q, *o):
    return run("build/pure", "sql", d + "/app.pure", "--db", d + "/db", "--types", d + "/app.types.tsv", "--hide", d + "/hide", "--limit", "100000", *o, q, ok=False)


def one(q):
    order = q.startswith("= ")
    q = q[2:] if order else q
    t0 = time.time(); p = psql(f"copy ({q}) to stdout;", ok=False); t1 = time.time(); m = pure(q); t2 = time.time()
    if p.returncode:
        return q, "Postgres refuses it: " + p.stderr[:300], 0, 0
    if m.returncode:
        return q, "pure sql refuses it: " + (m.stderr or m.stdout)[-400:] + f" (exit {m.returncode})", 0, 0
    a, b = rows(p.stdout), rows(m.stdout)[1:]
    if not order:
        a.sort(); b.sort()
    if a != b:
        i = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
        return q, f"{len(a)} and {len(b)} rows; first difference at {i}:\n  Postgres {a[i:i+1]}\n  pure sql {b[i:i+1]}", 0, 0
    return q, "", t1 - t0, t2 - t1


def bad(q, pg=True):
    p, m = psql(q, ok=False) if pg else None, pure(q)
    return q, "" if (not pg or p.returncode) and m.returncode == 1 and m.stderr.startswith("sql: ") else f"Postgres {p and p.returncode}, pure sql {m.returncode}: {m.stderr[:200]}{m.stdout[:200]}"


qs = [q for q in QUERIES if q and (not A.only or A.only in q)]
if A.file:
    qs = [q.strip() for q in re.split(r"^--$", open(A.file).read(), flags=re.M) if q.strip()]
fails = 0
with concurrent.futures.ThreadPoolExecutor(4) as ex:
    for q, why, a, b in ex.map(one, qs):
        if why:
            fails += 1
            print(f"DIFFERS: {q}\n  {why}\n")
    if not A.only and not A.file:
        for q, why in list(ex.map(bad, ERRORS)) + [bad(q, False) for q in WRITES]:
            if why:
                fails += 1
                print(f"NOT REFUSED ALIKE: {q}\n  {why}\n")
print(f"sql: {len(qs)} queries against Postgres, {fails} differ")
if not A.keep:
    shutil.rmtree(d); psql(f"drop database {NAME};", A.url)
sys.exit(fails > 0)
