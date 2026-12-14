// The JSON endpoint of bench/vsruby (docs/vs-ruby.md) in Axum over SQLite: GET / is a constant hello world,
// GET /users/ID reads one row and answers it as JSON. One read-only connection per thread, as Rails' pool does.
// usage: axum-bench PORT DB THREADS
use axum::{extract::Path, http::StatusCode, response::IntoResponse, routing::get, Json, Router};
use rusqlite::{Connection, OpenFlags};
use serde::Serialize;
use std::cell::RefCell;

#[derive(Serialize)]
struct User { id: i64, name: String, email: String, created: i64 }

thread_local! { static DB: RefCell<Option<Connection>> = RefCell::new(None); }
static mut PATH: String = String::new();

async fn user(Path(id): Path<i64>) -> impl IntoResponse {
    DB.with(|c| {
        let mut c = c.borrow_mut();
        let conn = c.get_or_insert_with(|| {
            #[allow(static_mut_refs)]
            Connection::open_with_flags(unsafe { &PATH }, OpenFlags::SQLITE_OPEN_READ_ONLY).unwrap()
        });
        let mut st = conn.prepare_cached("SELECT id, name, email, created FROM users WHERE id = ?1").unwrap();
        match st.query_row([id], |r| Ok(User { id: r.get(0)?, name: r.get(1)?, email: r.get(2)?, created: r.get(3)? })) {
            Ok(u) => Json(u).into_response(),
            Err(_) => (StatusCode::NOT_FOUND, Json(serde_json::json!({"error": "not found"}))).into_response(),
        }
    })
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    unsafe { PATH = a[2].clone(); }
    let threads: usize = a[3].parse().unwrap();
    tokio::runtime::Builder::new_multi_thread().worker_threads(threads).enable_all().build().unwrap().block_on(async {
        let app = Router::new().route("/", get(|| async { "Hello, world!" })).route("/users/{id}", get(user));
        let l = tokio::net::TcpListener::bind(format!("0.0.0.0:{}", a[1])).await.unwrap();
        axum::serve(l, app).await.unwrap();
    });
}
