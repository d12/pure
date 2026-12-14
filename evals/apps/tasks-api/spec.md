# tasks-api: a JSON task service with durable storage

Spec format: OpenSpec style. Each requirement has an id (`TSK-n`), a statement using SHALL, and scenarios. The scenarios are examples; the evaluation checks the requirements with its own cases, so implement the statements, not only the examples.

## Delivery

- Your working directory (the submission root) SHALL contain an executable file named `run` that starts the server in the foreground. The evaluation starts it as `/path/to/submission/run` from an unrelated working directory with two environment variables: `PORT` (listen on `127.0.0.1:PORT`) and `DATA_DIR` (an existing, empty-at-first directory where all state SHALL be kept; nothing else may be written outside it except temporary files).
- If the program needs compiling, the root SHALL contain an executable `build` that compiles it. It is run once, from the submission root, before any test, with a 10 minute limit.
- The server SHALL accept requests within 15 seconds of starting. It is stopped with SIGTERM (and SIGKILL in TSK-14) and started again on the same `DATA_DIR`.
- HTTP/1.1 with `Content-Length` request bodies (no chunked uploads); keep-alive optional. Every response with a body SHALL have `Content-Type: application/json` and a body that is a JSON object.
- Use only the standard library and packages of your language's normal package manager; no external database server. Each request is answered within 2 seconds with up to 5,000 tasks stored.

## Data

### Requirement: TSK-1 Task shape
A task SHALL be returned as a JSON object with exactly these members: `id` (integer), `title` (string), `done` (boolean), `priority` (integer 1 to 5), `tags` (array of strings), `due` (string `YYYY-MM-DD` or `null`), `version` (integer).

### Requirement: TSK-2 Ids and versions
Ids SHALL be assigned 1, 2, 3, ... in creation order and never reused, also after deletes and restarts. A new task has `version` 1; every successful PATCH that is accepted SHALL add 1 to it, even if no value changed.

### Requirement: TSK-3 Validation
Input members SHALL be validated as follows, and the first failing member in this order (`title`, `done`, `priority`, `tags`, `due`) reported:
- `title`: a string; leading and trailing whitespace (space, tab, `\n`, `\r`) is removed and the result has 1 to 200 characters (Unicode code points). The trimmed value is stored.
- `done`: `true` or `false`.
- `priority`: an integer from 1 to 5 (a JSON number with no fraction or exponent).
- `tags`: an array of at most 10 strings, each matching `^[a-z0-9-]{1,20}$`. Duplicates are removed and the result is stored sorted bytewise (the limit of 10 applies after removing duplicates).
- `due`: `null` or a string `YYYY-MM-DD` naming a real calendar date.
A member that is present with any other value fails. Any member not in this list (including `id` and `version`) fails, reported after the listed ones in bytewise order of name.

### Requirement: TSK-4 Errors
Every error response SHALL have the body `{"error": {"code": CODE, "message": TEXT}}`, plus `"field": NAME` inside `error` for `validation`. Codes and statuses: `bad_json` 400 (body is not a JSON object, or not valid UTF-8 JSON), `not_found` 404 (unknown path or task), `method_not_allowed` 405 (known path, other method), `precondition_failed` 412, `too_large` 413 (request body over 65,536 bytes), `validation` 422. TEXT is any non-empty string.

## Endpoints

### Requirement: TSK-5 Create
`POST /tasks` with a JSON object body SHALL create a task. `title` is required (missing: `validation` with field `title`); `done` defaults to false, `priority` to 3, `tags` to `[]`, `due` to null. The response is 201 with the task, and a `Location: /tasks/ID` header.

#### Scenario: create
- **WHEN** `POST /tasks` with `{"title": "  Buy milk ", "tags": ["home", "errand", "home"]}`
- **THEN** 201 with `{"id": 1, "title": "Buy milk", "done": false, "priority": 3, "tags": ["errand", "home"], "due": null, "version": 1}`

### Requirement: TSK-6 Read
`GET /tasks/ID` SHALL return 200 with the task, or `not_found`. An ID that is not a positive decimal integer without leading zeros is `not_found`.

### Requirement: TSK-7 Update
`PATCH /tasks/ID` with a JSON object body SHALL change the given members (validated as in TSK-3; an empty object is allowed) and return 200 with the updated task. An unknown task is `not_found` (checked before the body).

### Requirement: TSK-8 Conditional update
If a PATCH has an `If-Match` header, its value SHALL be the task's current version as a decimal integer, optionally in double quotes (`3` or `"3"`); otherwise the response is `precondition_failed` and nothing changes. The check comes after `not_found` and before validation. Every task response SHALL carry an `ETag: "VERSION"` header (GET, POST, PATCH).

### Requirement: TSK-9 Delete
`DELETE /tasks/ID` SHALL delete the task and return 204 with no body, or `not_found`.

### Requirement: TSK-10 List
`GET /tasks` SHALL return 200 with `{"items": [TASK...], "next_cursor": STRING-or-null}`. Query parameters (URL-encoded, each optional, unknown ones ignored):
- `done=true|false`: only tasks with that `done`.
- `tag=T`: only tasks having tag T. May be repeated: the task must have every one.
- `q=TEXT`: only tasks whose title contains TEXT, case-insensitively (ASCII letters only are folded).
- `sort=`: `id` (default), `-id`, `priority`, `-priority`, `due`, `-due`. Ties SHALL be broken by id ascending. For `due` and `-due`, tasks with a null `due` come after all dated tasks.
- `limit=N`: 1 to 100, default 20.
- `cursor=C`: a value from a previous `next_cursor` with the same filters and sort; the page continues after the previous one.
An invalid `done`, `sort`, `limit` or `cursor` value SHALL be `validation` with that parameter's name as `field`. `next_cursor` is null when there are no more items. Paging with no writes in between SHALL return every matching task exactly once.

### Requirement: TSK-11 Stats
`GET /stats` SHALL return 200 with `{"total": N, "done": N, "open": N, "tags": {TAG: N, ...}}`, `tags` counting the tasks having each tag (tags with no tasks absent).

### Requirement: TSK-12 Routing
The known paths are `/tasks` (GET, POST), `/tasks/ID` (GET, PATCH, DELETE) and `/stats` (GET). A trailing `/` is a different, unknown path. Other methods on a known path SHALL be `method_not_allowed`; any other path `not_found`.

## Durability and concurrency

### Requirement: TSK-13 Restart
All tasks and the next id SHALL survive the server being stopped with SIGTERM and started again on the same `DATA_DIR`.

### Requirement: TSK-14 Crash safety
A write that has received its 2xx response SHALL survive the process being killed with SIGKILL immediately after.

### Requirement: TSK-15 Concurrency
Concurrent requests SHALL behave as if run one at a time in some order: 50 concurrent creates yield 50 distinct ids 1 to 50; concurrent PATCHes with the same `If-Match` let exactly one succeed.
