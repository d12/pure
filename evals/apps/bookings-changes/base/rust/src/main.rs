use serde_json::{json, Map, Value};
use std::collections::HashMap;
use std::fs::{File, OpenOptions};
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Mutex};

// ---------- time ----------

fn days_from_civil(y: i64, m: i64, d: i64) -> i64 {
    let y = if m <= 2 { y - 1 } else { y };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400;
    let mp = (m + 9) % 12;
    let doy = (153 * mp + 2) / 5 + d - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe - 719468
}

fn civil_from_days(z: i64) -> (i64, i64, i64) {
    let z = z + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    (if m <= 2 { y + 1 } else { y }, m, d)
}

fn digits(s: &[u8]) -> Option<i64> {
    if s.is_empty() || !s.iter().all(|c| c.is_ascii_digit()) {
        return None;
    }
    Some(s.iter().fold(0i64, |a, c| a * 10 + (c - b'0') as i64))
}

fn parse_date(s: &str) -> Option<i64> {
    let b = s.as_bytes();
    if b.len() != 10 || b[4] != b'-' || b[7] != b'-' {
        return None;
    }
    let y = digits(&b[0..4])?;
    let m = digits(&b[5..7])?;
    let d = digits(&b[8..10])?;
    if !(1..=12).contains(&m) || d < 1 {
        return None;
    }
    let leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    let mdays = [31, if leap { 29 } else { 28 }, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
    if d > mdays[(m - 1) as usize] {
        return None;
    }
    Some(days_from_civil(y, m, d))
}

fn parse_ts(s: &str) -> Option<i64> {
    let b = s.as_bytes();
    if b.len() != 20 || b[10] != b'T' || b[13] != b':' || b[16] != b':' || b[19] != b'Z' {
        return None;
    }
    let day = parse_date(&s[0..10])?;
    let h = digits(&b[11..13])?;
    let mi = digits(&b[14..16])?;
    let se = digits(&b[17..19])?;
    if h > 23 || mi > 59 || se > 59 {
        return None;
    }
    Some(day * 86400 + h * 3600 + mi * 60 + se)
}

fn fmt_ts(t: i64) -> String {
    let d = t.div_euclid(86400);
    let r = t.rem_euclid(86400);
    let (y, m, dd) = civil_from_days(d);
    format!("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", y, m, dd, r / 3600, r / 60 % 60, r % 60)
}

fn weekday(day: i64) -> usize {
    (day + 3).rem_euclid(7) as usize // 0 = mon
}

const DAYS: [&str; 7] = ["mon", "tue", "wed", "thu", "fri", "sat", "sun"];

fn parse_hm(s: &str) -> Option<i64> {
    let b = s.as_bytes();
    if b.len() != 5 || b[2] != b':' {
        return None;
    }
    let h = digits(&b[0..2])?;
    let m = digits(&b[3..5])?;
    if m > 59 || h > 24 || (h == 24 && m != 0) {
        return None;
    }
    Some(h * 60 + m)
}

fn parse_tz(s: &str) -> Option<i64> {
    let b = s.as_bytes();
    if b.len() != 6 || (b[0] != b'+' && b[0] != b'-') || b[3] != b':' {
        return None;
    }
    let h = digits(&b[1..3])?;
    let m = digits(&b[4..6])?;
    if m % 15 != 0 || m > 45 {
        return None;
    }
    let t = if b[0] == b'-' { -(h * 60 + m) } else { h * 60 + m };
    if !(-720..=840).contains(&t) {
        return None;
    }
    Some(t)
}

// ---------- model ----------

struct User {
    id: i64,
    name: String,
    token: String,
}

#[derive(Clone)]
struct Room {
    id: i64,
    name: String,
    tz: String,
    open: i64,
    close: i64,
    days: Vec<usize>,
}

#[derive(Clone)]
struct Booking {
    id: i64,
    room_id: i64,
    user_id: i64,
    title: String,
    start: i64,
    end: i64,
    status: String,
    version: i64,
}

struct Idem {
    body: Vec<u8>,
    resp: Resp,
}

#[derive(Clone)]
struct Resp {
    status: u16,
    body: String,
    headers: Vec<(String, String)>,
}

fn hm(m: i64) -> String {
    format!("{:02}:{:02}", m / 60, m % 60)
}

impl Room {
    fn json(&self) -> Value {
        json!({"id": self.id, "name": self.name, "tz": self.tz, "open": hm(self.open), "close": hm(self.close),
               "days": self.days.iter().map(|d| DAYS[*d]).collect::<Vec<_>>()})
    }
    fn tzmin(&self) -> i64 {
        parse_tz(&self.tz).unwrap_or(0)
    }
    fn fits(&self, start: i64, end: i64) -> bool {
        let off = self.tzmin() * 60;
        let ls = start + off;
        let le = end + off;
        let d = ls.div_euclid(86400);
        if !self.days.contains(&weekday(d)) {
            return false;
        }
        ls >= d * 86400 + self.open * 60 && le <= d * 86400 + self.close * 60
    }
}

impl Booking {
    fn json(&self) -> Value {
        json!({"id": self.id, "room_id": self.room_id, "user_id": self.user_id, "title": self.title,
               "start": fmt_ts(self.start), "end": fmt_ts(self.end), "status": self.status, "version": self.version})
    }
}

struct State {
    users: Vec<User>,
    tokens: HashMap<String, i64>,
    rooms: Vec<Room>,
    bookings: Vec<Booking>,
    idem: HashMap<(i64, String), Idem>,
    log: File,
    admin: String,
    pending: Vec<Value>,
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|c| format!("{:02x}", c)).collect()
}
fn unhex(s: &str) -> Vec<u8> {
    (0..s.len() / 2).map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap_or(0)).collect()
}

fn upsert<T>(v: &mut Vec<T>, id: i64, x: T) {
    let i = (id - 1) as usize;
    if i < v.len() {
        v[i] = x;
    } else {
        v.push(x);
    }
}

impl State {
    fn rec_user(&mut self, id: i64) {
        let u = &self.users[(id - 1) as usize];
        self.pending.push(json!({"k":"u","id":u.id,"name":u.name,"token":u.token}));
    }
    fn rec_room(&mut self, id: i64) {
        let r = self.rooms[(id - 1) as usize].json();
        self.pending.push(json!({"k":"r","v":r}));
    }
    fn rec_booking(&mut self, id: i64) {
        let b = self.bookings[(id - 1) as usize].json();
        self.pending.push(json!({"k":"b","v":b}));
    }
    fn apply(&mut self, r: &Value) -> Option<()> {
        let k = r.get("k")?.as_str()?;
        match k {
            "u" => {
                let id = r["id"].as_i64()?;
                let token = r["token"].as_str()?.to_string();
                self.tokens.insert(token.clone(), id);
                upsert(&mut self.users, id, User { id, name: r["name"].as_str()?.to_string(), token });
            }
            "r" => {
                let v = &r["v"];
                let id = v["id"].as_i64()?;
                let days = v["days"].as_array()?.iter().filter_map(|d| DAYS.iter().position(|x| Some(*x) == d.as_str())).collect();
                let room = Room {
                    id,
                    name: v["name"].as_str()?.to_string(),
                    tz: v["tz"].as_str()?.to_string(),
                    open: parse_hm(v["open"].as_str()?)?,
                    close: parse_hm(v["close"].as_str()?)?,
                    days,
                };
                upsert(&mut self.rooms, id, room);
            }
            "b" => {
                let v = &r["v"];
                let id = v["id"].as_i64()?;
                let b = Booking {
                    id,
                    room_id: v["room_id"].as_i64()?,
                    user_id: v["user_id"].as_i64()?,
                    title: v["title"].as_str()?.to_string(),
                    start: parse_ts(v["start"].as_str()?)?,
                    end: parse_ts(v["end"].as_str()?)?,
                    status: v["status"].as_str()?.to_string(),
                    version: v["version"].as_i64()?,
                };
                upsert(&mut self.bookings, id, b);
            }
            "i" => {
                let uid = r["u"].as_i64()?;
                let key = r["key"].as_str()?.to_string();
                let headers = r["h"]
                    .as_array()?
                    .iter()
                    .filter_map(|h| Some((h[0].as_str()?.to_string(), h[1].as_str()?.to_string())))
                    .collect();
                let resp = Resp { status: r["s"].as_u64()? as u16, body: r["r"].as_str()?.to_string(), headers };
                self.idem.insert((uid, key), Idem { body: unhex(r["body"].as_str()?), resp });
            }
            _ => {}
        }
        Some(())
    }
    fn flush(&mut self) {
        if self.pending.is_empty() {
            return;
        }
        let mut line = Value::Array(std::mem::take(&mut self.pending)).to_string();
        line.push('\n');
        self.log.write_all(line.as_bytes()).expect("log write");
        self.log.sync_data().expect("fsync");
    }
}

// ---------- responses ----------

fn reason(s: u16) -> &'static str {
    match s {
        200 => "OK",
        201 => "Created",
        400 => "Bad Request",
        401 => "Unauthorized",
        403 => "Forbidden",
        404 => "Not Found",
        405 => "Method Not Allowed",
        409 => "Conflict",
        412 => "Precondition Failed",
        413 => "Payload Too Large",
        422 => "Unprocessable Entity",
        _ => "Error",
    }
}

fn ok(status: u16, v: Value) -> Resp {
    Resp { status, body: v.to_string(), headers: vec![] }
}

fn err(code: &str) -> Resp {
    let status = match code {
        "bad_json" => 400,
        "unauthorized" => 401,
        "forbidden" => 403,
        "not_found" => 404,
        "method_not_allowed" => 405,
        "conflict" | "quota_exceeded" | "invalid_state" => 409,
        "precondition_failed" => 412,
        "too_large" => 413,
        _ => 422,
    };
    ok(status, json!({"error": {"code": code, "message": code.replace('_', " ")}}))
}

fn verr(field: &str) -> Resp {
    ok(422, json!({"error": {"code": "validation", "message": format!("invalid {}", field), "field": field}}))
}

fn booking_resp(status: u16, b: &Booking) -> Resp {
    let mut r = ok(status, b.json());
    r.headers.push(("ETag".into(), format!("\"{}\"", b.version)));
    if status == 201 {
        r.headers.push(("Location".into(), format!("/bookings/{}", b.id)));
    }
    r
}

// ---------- request ----------

struct Req {
    method: String,
    path: String,
    query: Vec<(String, String)>,
    headers: Vec<(String, String)>,
    body: Vec<u8>,
}

impl Req {
    fn header(&self, n: &str) -> Option<&str> {
        self.headers.iter().find(|(k, _)| k.eq_ignore_ascii_case(n)).map(|(_, v)| v.as_str())
    }
    fn q(&self, n: &str) -> Option<&str> {
        self.query.iter().find(|(k, _)| k == n).map(|(_, v)| v.as_str())
    }
}

fn pct_decode(s: &str) -> String {
    let b = s.as_bytes();
    let mut out = Vec::new();
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' && i + 2 < b.len() {
            if let Some(v) = std::str::from_utf8(&b[i + 1..i + 3]).ok().and_then(|h| u8::from_str_radix(h, 16).ok()) {
                out.push(v);
                i += 3;
                continue;
            }
        }
        out.push(if b[i] == b'+' { b' ' } else { b[i] });
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn parse_id(s: &str) -> Option<i64> {
    if s.is_empty() || s.starts_with('0') || !s.bytes().all(|c| c.is_ascii_digit()) {
        return None;
    }
    s.parse::<i64>().ok()
}

enum Route {
    Users,
    Me,
    Rooms,
    Room(i64),
    Avail(i64),
    Bookings,
    Booking(i64),
    Cancel(i64),
}

fn route(path: &str) -> Option<(Route, &'static [&'static str])> {
    let segs: Vec<&str> = path.strip_prefix('/')?.split('/').collect();
    Some(match segs.as_slice() {
        ["users"] => (Route::Users, &["POST"]),
        ["me"] => (Route::Me, &["GET"]),
        ["rooms"] => (Route::Rooms, &["GET", "POST"]),
        ["rooms", id] => (Route::Room(parse_id(id)?), &["GET", "PATCH"]),
        ["rooms", id, "availability"] => (Route::Avail(parse_id(id)?), &["GET"]),
        ["bookings"] => (Route::Bookings, &["GET", "POST"]),
        ["bookings", id] => (Route::Booking(parse_id(id)?), &["GET", "PATCH"]),
        ["bookings", id, "cancel"] => (Route::Cancel(parse_id(id)?), &["POST"]),
        _ => return None,
    })
}

#[derive(Clone, Copy, PartialEq)]
enum Who {
    Admin,
    User(i64),
}

fn trim_ws(s: &str) -> &str {
    s.trim_matches(|c| matches!(c, ' ' | '\t' | '\n' | '\r'))
}

fn valid_name(v: &Value) -> Option<String> {
    let s = trim_ws(v.as_str()?);
    let n = s.chars().count();
    if (1..=50).contains(&n) { Some(s.to_string()) } else { None }
}

fn json_obj(body: &[u8]) -> Result<Map<String, Value>, Resp> {
    match serde_json::from_slice::<Value>(body) {
        Ok(Value::Object(m)) => Ok(m),
        _ => Err(err("bad_json")),
    }
}

fn check_unknown(m: &Map<String, Value>, known: &[&str]) -> Result<(), Resp> {
    // serde_json's default Map is a BTreeMap: keys iterate in bytewise order
    for k in m.keys() {
        if !known.contains(&k.as_str()) {
            return Err(verr(k));
        }
    }
    Ok(())
}

fn random_token() -> String {
    const A: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    let mut buf = [0u8; 32];
    File::open("/dev/urandom").and_then(|mut f| f.read_exact(&mut buf)).expect("urandom");
    buf.iter().map(|b| A[(*b & 63) as usize] as char).collect()
}

fn now_of(req: &Req) -> i64 {
    if let Some(t) = req.header("X-Now").and_then(|h| parse_ts(h.trim())) {
        return t;
    }
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs() as i64).unwrap_or(0)
}

type R = Result<Resp, Resp>;

fn handle(st: &mut State, req: &Req) -> Resp {
    match handle_inner(st, req) {
        Ok(r) | Err(r) => r,
    }
}

fn handle_inner(st: &mut State, req: &Req) -> R {
    let (rt, methods) = route(&req.path).ok_or_else(|| err("not_found"))?;
    if !methods.contains(&req.method.as_str()) {
        return Err(err("method_not_allowed"));
    }
    if req.body.len() > 65536 {
        return Err(err("too_large"));
    }
    if let Route::Users = rt {
        return create_user(st, req);
    }
    let auth = req.header("Authorization").unwrap_or("");
    let tok = auth.strip_prefix("Bearer ").ok_or_else(|| err("unauthorized"))?;
    let who = if !st.admin.is_empty() && tok == st.admin {
        Who::Admin
    } else {
        Who::User(*st.tokens.get(tok).ok_or_else(|| err("unauthorized"))?)
    };
    let now = now_of(req);
    let m = req.method.as_str();
    match rt {
        Route::Me => Ok(match who {
            Who::Admin => ok(200, json!({"id": 0, "name": "admin"})),
            Who::User(id) => ok(200, json!({"id": id, "name": st.users[(id - 1) as usize].name})),
        }),
        Route::Rooms if m == "GET" => Ok(ok(200, json!({"items": st.rooms.iter().map(|r| r.json()).collect::<Vec<_>>()}))),
        Route::Rooms => {
            admin_only(who)?;
            room_write(st, req, None)
        }
        Route::Room(id) if m == "GET" => Ok(ok(200, get_room(st, id)?.json())),
        Route::Room(id) => {
            admin_only(who)?;
            get_room(st, id)?;
            room_write(st, req, Some(id))
        }
        Route::Avail(id) => availability(st, req, id),
        Route::Bookings if m == "GET" => list_bookings(st, req, who),
        Route::Bookings => {
            let uid = match who {
                Who::Admin => return Err(err("forbidden")),
                Who::User(u) => u,
            };
            create_booking_idem(st, req, uid, now)
        }
        Route::Booking(id) => {
            let b = get_booking(st, id, who)?;
            if m == "GET" {
                return Ok(booking_resp(200, &b));
            }
            if_match(req, &b)?;
            patch_booking(st, req, b, now)
        }
        Route::Cancel(id) => {
            let b = get_booking(st, id, who)?;
            if_match(req, &b)?;
            cancel_booking(st, b, now)
        }
        Route::Users => unreachable!(),
    }
}

fn admin_only(who: Who) -> Result<(), Resp> {
    if who == Who::Admin { Ok(()) } else { Err(err("forbidden")) }
}

fn get_room(st: &State, id: i64) -> Result<&Room, Resp> {
    st.rooms.get((id - 1) as usize).ok_or_else(|| err("not_found"))
}

fn get_booking(st: &State, id: i64, who: Who) -> Result<Booking, Resp> {
    let b = st.bookings.get((id - 1) as usize).ok_or_else(|| err("not_found"))?;
    if let Who::User(u) = who {
        if b.user_id != u {
            return Err(err("not_found"));
        }
    }
    Ok(b.clone())
}

fn if_match(req: &Req, b: &Booking) -> Result<(), Resp> {
    if let Some(h) = req.header("If-Match") {
        let h = h.trim();
        let inner = if h.len() >= 2 && h.starts_with('"') && h.ends_with('"') { &h[1..h.len() - 1] } else { h };
        if inner.len() > 18 || digits(inner.as_bytes()) != Some(b.version) || (inner.len() > 1 && inner.starts_with('0')) {
            return Err(err("precondition_failed"));
        }
    }
    Ok(())
}

fn create_user(st: &mut State, req: &Req) -> R {
    let m = json_obj(&req.body)?;
    let name = m.get("name").and_then(valid_name).ok_or_else(|| verr("name"))?;
    let id = st.users.len() as i64 + 1;
    let mut token = random_token();
    while st.tokens.contains_key(&token) || token == st.admin {
        token = random_token();
    }
    st.tokens.insert(token.clone(), id);
    st.users.push(User { id, name: name.clone(), token: token.clone() });
    st.rec_user(id);
    Ok(ok(201, json!({"id": id, "name": name, "token": token})))
}

fn room_write(st: &mut State, req: &Req, id: Option<i64>) -> R {
    let m = json_obj(&req.body)?;
    let mut room = match id {
        Some(i) => st.rooms[(i - 1) as usize].clone(),
        None => Room { id: st.rooms.len() as i64 + 1, name: String::new(), tz: String::new(), open: 0, close: 0, days: vec![] },
    };
    let creating = id.is_none();
    let need = |f: &str| -> Result<Option<&Value>, Resp> {
        match m.get(f) {
            None if creating => Err(verr(f)),
            v => Ok(v),
        }
    };
    if let Some(v) = need("name")? {
        room.name = valid_name(v).ok_or_else(|| verr("name"))?;
    }
    if let Some(v) = need("tz")? {
        let s = v.as_str().ok_or_else(|| verr("tz"))?;
        parse_tz(s).ok_or_else(|| verr("tz"))?;
        room.tz = s.to_string();
    }
    if let Some(v) = need("open")? {
        let t = v.as_str().and_then(parse_hm).filter(|t| t % 15 == 0 && *t <= 23 * 60 + 45).ok_or_else(|| verr("open"))?;
        room.open = t;
    }
    if let Some(v) = need("close")? {
        let t = v.as_str().and_then(parse_hm).filter(|t| t % 15 == 0 && *t >= 15).ok_or_else(|| verr("close"))?;
        room.close = t;
    }
    if room.open >= room.close {
        return Err(verr("close"));
    }
    if let Some(v) = need("days")? {
        let arr = v.as_array().filter(|a| !a.is_empty()).ok_or_else(|| verr("days"))?;
        let mut seen = [false; 7];
        for d in arr {
            let i = d.as_str().and_then(|s| DAYS.iter().position(|x| *x == s)).ok_or_else(|| verr("days"))?;
            if seen[i] {
                return Err(verr("days"));
            }
            seen[i] = true;
        }
        room.days = (0..7).filter(|i| seen[*i]).collect();
    }
    check_unknown(&m, &["name", "tz", "open", "close", "days"])?;
    let lname = room.name.to_ascii_lowercase();
    if st.rooms.iter().any(|r| r.id != room.id && r.name.to_ascii_lowercase() == lname) {
        return Err(err("conflict"));
    }
    let rid = room.id;
    let out = room.json();
    upsert(&mut st.rooms, rid, room);
    st.rec_room(rid);
    Ok(ok(if creating { 201 } else { 200 }, out))
}

fn availability(st: &State, req: &Req, id: i64) -> R {
    let room = get_room(st, id)?;
    let ds = req.q("date").unwrap_or("");
    let d = parse_date(ds).ok_or_else(|| verr("date"))?;
    let mut free = vec![];
    if room.days.contains(&weekday(d)) {
        let off = room.tzmin() * 60;
        let ws = d * 86400 + room.open * 60 - off;
        let we = d * 86400 + room.close * 60 - off;
        let mut bs: Vec<(i64, i64)> = st
            .bookings
            .iter()
            .filter(|b| b.room_id == id && b.status == "confirmed" && b.start < we && b.end > ws)
            .map(|b| (b.start, b.end))
            .collect();
        bs.sort();
        let mut cur = ws;
        for (s, e) in bs {
            if s > cur {
                free.push(json!({"start": fmt_ts(cur), "end": fmt_ts(s)}));
            }
            cur = cur.max(e);
        }
        if cur < we {
            free.push(json!({"start": fmt_ts(cur), "end": fmt_ts(we)}));
        }
    }
    Ok(ok(200, json!({"date": ds, "free": free})))
}

fn ts_field(m: &Map<String, Value>, f: &str) -> Result<Option<i64>, Resp> {
    match m.get(f) {
        None => Ok(None),
        Some(v) => v.as_str().and_then(parse_ts).map(Some).ok_or_else(|| verr(f)),
    }
}

fn title_field(m: &Map<String, Value>) -> Result<Option<String>, Resp> {
    match m.get("title") {
        None => Ok(None),
        Some(v) => v.as_str().filter(|s| s.chars().count() <= 100).map(|s| Some(s.to_string())).ok_or_else(|| verr("title")),
    }
}

fn slot_ok(room: &Room, s: i64, e: i64, now: i64) -> bool {
    s % 900 == 0 && e % 900 == 0 && e > s && e - s <= 4 * 3600 && s >= now && room.fits(s, e)
}

fn overlaps_confirmed(st: &State, room_id: i64, s: i64, e: i64, except: i64) -> bool {
    st.bookings.iter().any(|b| b.room_id == room_id && b.id != except && b.status == "confirmed" && b.start < e && s < b.end)
}

fn active_count(st: &State, uid: i64, now: i64) -> usize {
    st.bookings.iter().filter(|b| b.user_id == uid && b.status == "confirmed" && b.end > now).count()
}

fn create_booking_idem(st: &mut State, req: &Req, uid: i64, now: i64) -> R {
    let key = req.header("Idempotency-Key").filter(|k| !k.is_empty() && k.len() <= 64 && k.bytes().all(|c| (0x20..0x7f).contains(&c)));
    let Some(key) = key else { return create_booking(st, req, uid, now) };
    let k = (uid, key.to_string());
    if let Some(prev) = st.idem.get(&k) {
        let same = match (serde_json::from_slice::<Value>(&prev.body), serde_json::from_slice::<Value>(&req.body)) {
            (Ok(a), Ok(b)) => a == b,
            _ => prev.body == req.body,
        };
        return if same { Ok(prev.resp.clone()) } else { Err(err("idempotency_mismatch")) };
    }
    let resp = match create_booking(st, req, uid, now) {
        Ok(r) | Err(r) => r,
    };
    st.pending.push(json!({"k":"i","u":uid,"key":key,"body":hex(&req.body),"s":resp.status,"r":resp.body,
        "h": resp.headers.iter().map(|(a,b)| json!([a,b])).collect::<Vec<_>>()}));
    st.idem.insert(k, Idem { body: req.body.clone(), resp: resp.clone() });
    Ok(resp)
}

fn create_booking(st: &mut State, req: &Req, uid: i64, now: i64) -> R {
    let m = json_obj(&req.body)?;
    let room_id = m
        .get("room_id")
        .and_then(|v| v.as_i64())
        .filter(|i| *i >= 1 && (*i as usize) <= st.rooms.len())
        .ok_or_else(|| verr("room_id"))?;
    let start = ts_field(&m, "start")?.ok_or_else(|| verr("start"))?;
    let end = ts_field(&m, "end")?.ok_or_else(|| verr("end"))?;
    let title = title_field(&m)?.unwrap_or_default();
    let waitlist = match m.get("waitlist") {
        None => false,
        Some(v) => v.as_bool().ok_or_else(|| verr("waitlist"))?,
    };
    check_unknown(&m, &["room_id", "start", "end", "title", "waitlist"])?;
    if !slot_ok(&st.rooms[(room_id - 1) as usize], start, end, now) {
        return Err(err("slot_invalid"));
    }
    let status = if overlaps_confirmed(st, room_id, start, end, 0) {
        if waitlist { "waitlisted" } else { return Err(err("conflict")) }
    } else {
        "confirmed"
    };
    if status == "confirmed" && active_count(st, uid, now) >= 3 {
        return Err(err("quota_exceeded"));
    }
    let id = st.bookings.len() as i64 + 1;
    let b = Booking { id, room_id, user_id: uid, title, start, end, status: status.into(), version: 1 };
    st.bookings.push(b.clone());
    st.rec_booking(id);
    Ok(booking_resp(201, &b))
}

fn promote(st: &mut State, room_id: i64, now: i64) {
    let ids: Vec<i64> = st.bookings.iter().filter(|b| b.room_id == room_id && b.status == "waitlisted").map(|b| b.id).collect();
    for id in ids {
        let b = st.bookings[(id - 1) as usize].clone();
        if b.start >= now && !overlaps_confirmed(st, room_id, b.start, b.end, id) && active_count(st, b.user_id, now) < 3 {
            let bm = &mut st.bookings[(id - 1) as usize];
            bm.status = "confirmed".into();
            bm.version += 1;
            st.rec_booking(id);
        }
    }
}

fn patch_booking(st: &mut State, req: &Req, mut b: Booking, now: i64) -> R {
    let m = json_obj(&req.body)?;
    let start = ts_field(&m, "start")?;
    let end = ts_field(&m, "end")?;
    let title = title_field(&m)?;
    check_unknown(&m, &["start", "end", "title"])?;
    if b.status == "cancelled" {
        return Err(err("invalid_state"));
    }
    let slot_given = start.is_some() || end.is_some();
    if slot_given && (b.status != "confirmed" || b.start < now) {
        return Err(err("invalid_state"));
    }
    let ns = start.unwrap_or(b.start);
    let ne = end.unwrap_or(b.end);
    if slot_given {
        if !slot_ok(&st.rooms[(b.room_id - 1) as usize], ns, ne, now) {
            return Err(err("slot_invalid"));
        }
        if overlaps_confirmed(st, b.room_id, ns, ne, b.id) {
            return Err(err("conflict"));
        }
    }
    let changed_slot = ns != b.start || ne != b.end;
    b.start = ns;
    b.end = ne;
    if let Some(t) = title {
        b.title = t;
    }
    b.version += 1;
    let id = b.id;
    let room_id = b.room_id;
    st.bookings[(id - 1) as usize] = b;
    st.rec_booking(id);
    if changed_slot {
        promote(st, room_id, now);
    }
    Ok(booking_resp(200, &st.bookings[(id - 1) as usize]))
}

fn cancel_booking(st: &mut State, mut b: Booking, now: i64) -> R {
    if b.status == "cancelled" || (b.status == "confirmed" && b.end <= now) {
        return Err(err("invalid_state"));
    }
    let was_confirmed = b.status == "confirmed";
    b.status = "cancelled".into();
    b.version += 1;
    let (id, room_id) = (b.id, b.room_id);
    st.bookings[(id - 1) as usize] = b;
    st.rec_booking(id);
    if was_confirmed {
        promote(st, room_id, now);
    }
    Ok(booking_resp(200, &st.bookings[(id - 1) as usize]))
}

fn list_bookings(st: &State, req: &Req, who: Who) -> R {
    let room = match req.q("room_id") {
        None => None,
        Some(v) => Some(parse_id(v).ok_or_else(|| verr("room_id"))?),
    };
    let status = match req.q("status") {
        None => None,
        Some(v) if ["confirmed", "waitlisted", "cancelled"].contains(&v) => Some(v),
        _ => return Err(verr("status")),
    };
    let from = match req.q("from") {
        None => None,
        Some(v) => Some(parse_ts(v).ok_or_else(|| verr("from"))?),
    };
    let to = match req.q("to") {
        None => None,
        Some(v) => Some(parse_ts(v).ok_or_else(|| verr("to"))?),
    };
    let limit = match req.q("limit") {
        None => 20,
        Some(v) => parse_id(v).filter(|n| *n <= 100).ok_or_else(|| verr("limit"))? as usize,
    };
    let cursor = match req.q("cursor") {
        None => None,
        Some(v) => Some(
            v.split_once('_')
                .and_then(|(a, b)| Some((a.parse::<i64>().ok()?, b.parse::<i64>().ok()?)))
                .ok_or_else(|| verr("cursor"))?,
        ),
    };
    let mut items: Vec<&Booking> = st
        .bookings
        .iter()
        .filter(|b| match who {
            Who::User(u) => b.user_id == u,
            Who::Admin => true,
        })
        .filter(|b| room.is_none_or(|r| b.room_id == r))
        .filter(|b| status.is_none_or(|s| b.status == s))
        .filter(|b| from.is_none_or(|f| b.end > f))
        .filter(|b| to.is_none_or(|t| b.start < t))
        .filter(|b| cursor.is_none_or(|c| (b.start, b.id) > c))
        .collect();
    items.sort_by_key(|b| (b.start, b.id));
    let more = items.len() > limit;
    items.truncate(limit);
    let next = if more { items.last().map(|b| Value::String(format!("{}_{}", b.start, b.id))) } else { None };
    Ok(ok(200, json!({"items": items.iter().map(|b| b.json()).collect::<Vec<_>>(), "next_cursor": next.unwrap_or(Value::Null)})))
}

// ---------- server ----------

fn read_req(r: &mut BufReader<TcpStream>) -> Option<(Req, bool)> {
    let mut line = String::new();
    loop {
        line.clear();
        if r.read_line(&mut line).ok()? == 0 {
            return None;
        }
        if !line.trim().is_empty() {
            break;
        }
    }
    let mut parts = line.split_whitespace();
    let method = parts.next()?.to_string();
    let target = parts.next()?.to_string();
    let version = parts.next().unwrap_or("HTTP/1.1").to_string();
    let mut headers = vec![];
    loop {
        let mut h = String::new();
        if r.read_line(&mut h).ok()? == 0 {
            return None;
        }
        let h = h.trim_end_matches(['\r', '\n']);
        if h.is_empty() {
            break;
        }
        if let Some((k, v)) = h.split_once(':') {
            headers.push((k.trim().to_string(), v.trim().to_string()));
        }
    }
    let cl: usize = headers
        .iter()
        .find(|(k, _)| k.eq_ignore_ascii_case("Content-Length"))
        .and_then(|(_, v)| v.parse().ok())
        .unwrap_or(0);
    // Read up to a cap; a bigger body is answered (too_large or an earlier fault) and the connection closed.
    let cap = 1 << 20;
    let take = cl.min(cap);
    let mut body = vec![0u8; take];
    r.read_exact(&mut body).ok()?;
    let mut close = cl > cap;
    if cl > take {
        body.push(0); // keeps the length over the limit
    }
    let conn = headers.iter().find(|(k, _)| k.eq_ignore_ascii_case("Connection")).map(|(_, v)| v.to_ascii_lowercase());
    if conn.as_deref() == Some("close") || (version == "HTTP/1.0" && conn.as_deref() != Some("keep-alive")) {
        close = true;
    }
    let (path, qs) = match target.split_once('?') {
        Some((p, q)) => (p.to_string(), q.to_string()),
        None => (target.clone(), String::new()),
    };
    let query = qs
        .split('&')
        .filter(|s| !s.is_empty())
        .map(|kv| {
            let (k, v) = kv.split_once('=').unwrap_or((kv, ""));
            (pct_decode(k), pct_decode(v))
        })
        .collect();
    Some((Req { method, path, query, headers, body }, close))
}

fn serve(stream: TcpStream, st: Arc<Mutex<State>>) {
    let _ = stream.set_nodelay(true);
    let mut w = match stream.try_clone() {
        Ok(w) => w,
        Err(_) => return,
    };
    let mut r = BufReader::new(stream);
    while let Some((req, close)) = read_req(&mut r) {
        let resp = {
            let mut g = st.lock().unwrap_or_else(|e| e.into_inner());
            let resp = handle(&mut g, &req);
            g.flush();
            resp
        };
        let mut out = format!(
            "HTTP/1.1 {} {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\n",
            resp.status,
            reason(resp.status),
            resp.body.len()
        );
        for (k, v) in &resp.headers {
            out.push_str(&format!("{}: {}\r\n", k, v));
        }
        if close {
            out.push_str("Connection: close\r\n");
        }
        out.push_str("\r\n");
        out.push_str(&resp.body);
        if w.write_all(out.as_bytes()).is_err() || close {
            break;
        }
    }
}

fn main() {
    let port = std::env::var("PORT").unwrap_or_else(|_| "8080".into());
    let dir = std::env::var("DATA_DIR").unwrap_or_else(|_| ".".into());
    let admin = std::env::var("ADMIN_TOKEN").unwrap_or_default();
    let path = std::path::Path::new(&dir).join("log.jsonl");
    let existing = std::fs::read(&path).unwrap_or_default();
    let mut st = State {
        users: vec![],
        tokens: HashMap::new(),
        rooms: vec![],
        bookings: vec![],
        idem: HashMap::new(),
        log: OpenOptions::new().create(true).append(true).open(&path).expect("open log"),
        admin,
        pending: vec![],
    };
    if let Ok(d) = File::open(&dir) {
        let _ = d.sync_all();
    }
    let mut good_len = 0usize;
    for line in existing.split_inclusive(|c| *c == b'\n') {
        if !line.ends_with(b"\n") {
            break;
        }
        match serde_json::from_slice::<Value>(line) {
            Ok(Value::Array(recs)) => {
                for r in &recs {
                    st.apply(r);
                }
                good_len += line.len();
            }
            _ => break,
        }
    }
    if good_len < existing.len() {
        // drop a torn tail so later appends start on a clean line
        let f = OpenOptions::new().write(true).open(&path).expect("open log");
        f.set_len(good_len as u64).expect("truncate");
        f.sync_all().ok();
    }
    let st = Arc::new(Mutex::new(st));
    let listener = TcpListener::bind(format!("127.0.0.1:{}", port)).expect("bind");
    for s in listener.incoming().flatten() {
        let st = st.clone();
        std::thread::spawn(move || serve(s, st));
    }
}
