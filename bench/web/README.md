# Pure against Axum and Express, and front-end bundle sizes

The README's Comparisons section. Sandbox Xeon, 4 vCPUs; one run each.

Web: the endpoint of `bench/vsruby` (`GET /users/ID` reads one of 10,000 rows and answers JSON) in Axum 0.8 over SQLite
(`axum/`, 4 tokio threads, per-thread read-only connections) and Express 5 on Node 22 over `node:sqlite` (`express/`,
4 processes through `node:cluster`), loaded by `bench/vsruby/load.sh` like Pure and Rails.

```bash
python3 bench/web/seed.py /tmp/users.db
(cd bench/web/axum && cargo build --release); (cd bench/web/express && npm install)
bench/vsruby/load.sh axum 8091 "/ /users/4242" bench/web/axum/target/release/axum-bench 8091 /tmp/users.db 4
bench/vsruby/load.sh express 8092 "/ /users/4242" node bench/web/express/app.js 8092 /tmp/users.db 4
python3 bench/vsruby/boot.py 8091 /users/42 bench/web/axum/target/release/axum-bench 8091 /tmp/users.db 1
```

| 2026-12-14 | `/` req/s | `/users/4242` req/s | p50 / p99 | memory under load (PSS) | boot |
|---|---:|---:|---:|---:|---:|
| Pure, 4 workers | 202,600 | 204,100 | 0.06 / 0.30 ms | 7.6 MB | 9.2 ms |
| Axum, 4 threads | 121,600 | 91,700 | 0.16 / 0.53 ms | 3.5 MB | 3.2 ms |
| Express, 4 processes | 35,900 | 31,200 | 0.36 / 4.47 ms | 340 MB | 72 ms |

Axum after a one-line edit: `cargo build` 0.54 s (debug), `cargo build --release` 10 s (LTO, one codegen unit).

Front end: `todo/build.sh` builds the todo app of `docs/frontend-wasm.md` in React 19.3.1, Vue 3.5.47 (esbuild 0.28.2,
production, minified) and Angular 22.3 (`ng build`, zoneless, signals): 69,359, 22,709 and 35,987 bytes gzipped (`-9`).
Pure's todo page is 10.3 KB (`docs/frontend-wasm.md`).
