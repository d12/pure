# Demo: small Pure programs, proofs, and Pure Draw

Everything runs from the repository root after `make` (it builds `build/pure`).

## 1. Hello world (`hello.pure`)

```
build/pure run examples/demo/hello.pure hello.main          # Hello, world!
build/pure run examples/demo/hello.pure hello.main Nat      # Hello, Nat!
build/pure build examples/demo/hello.pure hello.main -o hello && ./hello Nat   # a native executable
```

A program never does I/O: `hello.main` takes the arguments as a record and returns what to print as a record, and the
runtime does the printing. So its tests are plain function calls, and a claim (`hello-always-hello`) covers every
possible name at once.

## 2. A one-endpoint web app with a database (`counter.pure`)

```
build/pure serve examples/demo/counter.pure main --frame http.framer --trap http.trap --db /tmp/counter-db --port 8080
curl localhost:8080/        # You are visitor 1, 2, 3, ...  (stop and restart the server: it keeps counting)
```

Each request is one database transaction, committed to disk before the reply goes out.

## 3. Proofs

```
build/pure test examples/demo/counter.pure                              # tests: literal requests, no server
PURE_PROVE_ONLY=counter- build/pure prove examples/demo/counter.pure   # claims about the endpoint
PURE_PROVE_ONLY=demo-,wrong-demo build/pure prove examples/demo/proofs.pure
```

`counter.pure` proves, for every database and every request:

- `counter-home-always-200`: `GET /` succeeds whatever the database holds;
- `counter-never-5xx`: no request can make the server answer 5xx;
- `counter-counts-by-one`: `GET /` adds exactly one to the stored count.

`proofs.pure` has small claims about integers and byte strings, and one that looks true but is not:
`wrong-demo-abs-never-negative` ("abs is never negative") is refuted with the counterexample
`x = -9223372036854775808`, because 64-bit negation wraps. The claim after it is the fixed version, and it proves.
Claims named `wrong-*` are meant to be refuted. Without `PURE_PROVE_ONLY` the prover also lists the claims of the
libraries the file loads.

## 4. Pure Draw locally (a port of Excalidraw)

```
make draw                  # or: sh apps/excalidraw/run.sh 8080
```

Open http://localhost:8080/, press **Share**: the page moves to a room at `/r/ID`. Open that address in more tabs or
browsers (or on another machine at `http://YOUR-IP:8080/r/ID`) and everyone draws together, with live pointers. The
server keeps rooms in the Pure database in `build/draw-db`, so they survive a restart (`DB=/tmp/fresh make draw`
starts empty). `^C` stops it. The editor is Pure compiled to WebAssembly; the server is `pure serve`.
