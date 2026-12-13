# Live updates: long-lived connections, WebSockets and channels

Rails apps push changes to browsers with Action Cable: WebSocket connections, channels a client subscribes to, and `broadcast_to` from models or jobs. This document covers Pure's version. The split follows `docs/architecture.md`: the core gets protocol-neutral hooks for long-lived connections (`src/live.c`, included by `src/host.c`), the WebSocket protocol is Pure in `framework/websocket.pure`, channels are Pure in `framework/live.pure`, and `examples/app/feed.pure` pushes each new post to its author's followers as it commits.

```
pure serve lib/bytes.pure ... framework/websocket.pure framework/live.pure examples/app/feed.pure main \
  --frame live.framer --trap live.trap --push push --db DIR --key session=KEYFILE [--workers N]
```

## What the core provides

Three fields the host binds by name, and one hook. None of them knows a protocol.

| Field | Where | What the host does |
|---|---|---|
| `(state bytes)` | input record | the connection's state: "" on a new connection, then whatever the last call on it returned. The framer, the entry and `--push` all see it. |
| `(state bytes)` | output record | replaces the connection's state (at most 1 MiB; more closes the connection) |
| `(topics bytes)` | output record | 8-byte big-endian topic ids: the connection's subscriptions, replaced by every result that has the field. Each worker indexes them, topic to connections. |
| `(notify bytes)` | output record, `--tick` result | topic ids to publish once this call's commit is done |

**`--push FN`**, `(def FN ((d db) (x I)) P ...)` (or without the `db`, as the entry), with `I` the entry's input record and `P` a record of `out`, `close`, `state`, `topics`, `notify` and the db. When a topic a connection holds is published, the host runs `FN` on a snapshot that contains the commit that published it, with `in` = the topics that fired (deduplicated, sorted) and `state` = the connection's, sends `out`, and applies the rest as for any call. Its answer waits, like every answer, until what it read is durable (group commit).

**The state is the connection.** Nothing else outlives a call on a connection: a connection is a fold of pure steps over its messages and wakes, and a test replays one by threading `state` by hand (the `app-live-*` tests). The arena is still reset per call; the host keeps one malloc'd copy of each state.

**Publication crosses workers** through a ring of 65,536 slots in shared memory (a publisher takes a slot with one fetch-add, writes the topic, then the slot's stamp) and one pipe per worker, written once per publishing call, to wake the other event loops. Each worker drains the ring once per loop turn and wakes the connections it indexes under those topics. A worker that falls a whole ring behind, or reads a slot being overwritten, wakes every subscribed connection with every topic it holds.

**Wakes are hints, the database is the truth.** Publications between two pushes become one push, a push gets at most 64 fired topics (beyond that, all of its own), and an overrun wakes everyone. So a push must read what is new from the database after a cursor it keeps in `state`, never assume one call per event. That is also what makes delivery exact: a coalesced, delayed or spurious wake changes nothing, and a client that reconnects sends the cursor it has and gets the rest. Action Cable's broadcasts, by contrast, are lost when a client is not connected.

**Idle connections hold no buffers.** After a call, a connection with subscriptions frees its input buffer when nothing is buffered and its output buffer once flushed. Held memory is the connection record (about 0.7 KB), its state and its index entries.

The health port adds `live N subs N pushes N published N overruns N` (per worker).

## `framework/websocket.pure`: the protocol

RFC 6455 in Pure: the opening handshake (`ws.upgrade`, `ws.handshake`; `Sec-WebSocket-Accept` needs SHA-1 and base64, both written here: `ws.sha1`, `ws.b64`), the frame codec (`ws.frame-bytes` finds a frame's end, `ws.decode` unmasks, `ws.encode` writes server frames, `ws.close-frame`, `ws.pong`), and `ws.same-origin`, the check against cross-site WebSocket hijacking: browsers attach cookies to a WebSocket opened from any page, so a cookie-authenticated handshake must carry this site's `Origin` (or none: a non-browser client). Clients must mask; payloads are at most 64 KiB; fragmented messages and binary frames are answered with close 1003; no extensions are negotiated.

| Claim | Meaning | Time |
|---|---|---:|
| `ws-frame-within`, `ws-frame-bounded` | the framer never claims more bytes than are buffered, nor more than a maximal frame | 1-4 ms |
| `ws-decode-len` | a whole accepted frame decodes to exactly its payload length | 8 ms |
| `ws-encode-len`, `ws-encode-fin` | a server frame is header plus payload, always FIN | 1 ms |

Tests: SHA-1 against the FIPS 180 vectors, the RFC 6455 handshake and masked-frame examples, 1,000- and 70,000-byte frames, refusal of unmasked, reserved-bit and oversized frames.

## `framework/live.pure`: connections and channels

- `live.in`, `live.out` (the records the host binds), `live.reply` (the trap's answer).
- `live.framer` (`--frame`): while `state` is "", HTTP (`http.framer`); once upgraded, WebSocket frames, answering a protocol error with close 1002 and an oversized frame with 1009. `live.trap`: close 1011 on a WebSocket, a 500 on HTTP.
- The state of a WebSocket connection: `"W"`, the identity it acts for (be64, a user id), a credential the app re-checks on every push (a session token's hash), then up to 32 subscriptions of 17 bytes: channel, key (be64), cursor (be64). `live.open`, `live.subscribe` (add, or move a cursor), `live.unsubscribe`, `live.set-cursor`, `live.ident`, `live.cred`, `live.nsubs`, `live.channel`, `live.key`, `live.cursor`.
- A subscription's topic is `channel << 56 | key` (`live.topic`, proved injective for keys below 2^56), so `live.topics st` is the topic list and `live.ws-out d out st` returns it with the state: subscriptions follow the state by construction.
- `live.read` turns one frame into `(text data)` for the app, or answers ping, pong and close itself.
- The message protocol (JSON text frames): the client sends `{"command":"subscribe","channel":C,...}` and `unsubscribe`; the server sends `{"type":"welcome"}`, `confirm`, `reject`, `{"channel":C,"message":M}`, and `{"type":"disconnect","reason":R}` before closing (`live.welcome`, `live.confirm`, `live.reject`, `live.message`, `live.disconnect`).

There are no callbacks in Pure, so channels are not registered: the app's `main` and `push` dispatch on the channel number with `case`/`if`, which also makes every channel's authorisation visible in one function.

## In the feed app

- `GET /cable` upgrades when the request is a WebSocket handshake from this site with a live session (cookie or bearer; 426, 403 or 401 otherwise). The state records the user and `blake3(token)`.
- Channel `feed` is always the connection's own timeline: its key is the connection's user whatever the message says (`channel-key`; `app-live-feed-is-own`). Channel `posts` (`{"name":N}`) follows one user's public posts.
- **Broadcast on commit.** `main` compares `post.next-id` before and after the handler: for every post the transaction created, it notifies the author's `posts` topic and the `feed` topics of the author and every follower (`post-topics`). Any handler that creates a post broadcasts it, because the notification is derived from the data, not written in the handler.
- `push` (and a subscribe, for the backlog after a given `after`) re-checks the session first: a connection whose session ended (logout, expiry, sweep) gets `disconnect` and is closed. Then for each channel that fired it reads up to 20 rows after the cursor (`inbox.user.after`, `post.by-author.after`), sends each as a message with its JSON and its rendered `<li>` (escaped by `framework/html.pure`), and moves the cursor. A full page publishes the connection's own topics again, so the next page follows in the next loop turn.
- A feed entry goes out only if the viewer wrote it or follows its author (`feed-piece`, the same `keep` the `/feed` route uses): `app-live-feed-only-followed` is proved (3 ms). The timeline index tolerates stale entries after an unfollow, so this check is what keeps them out of the socket.
- `GET /live.js` is the page's client (about 600 bytes, served by the app): it subscribes with the newest id on the page as `after`, prepends each pushed item, and reconnects with its cursor.

Tests (14, `app-live-*`): the handshake and its refusals (no session, foreign origin, not an upgrade), subscribe with and without backlog, a post's notifications (followers yes, strangers no), push after a post and nothing on the next push, push only for fired channels, a forged feed subscription, the posts channel and an unknown user, logout ending delivery, ping and close, a backlog of 25 paged in 20s, and `/live.js`. A Playwright run against `pure serve` (sign up through the HTML form, follow, another user posts through the API) shows the post appear in the open page, escaped, over the cookie-authenticated WebSocket.

## Measurements

Sandbox Xeon (4 vCPUs shared by server and client), `bench/live/app.pure` (a subscriber per WebSocket, `POST /pub/K` commits a counter and notifies K, `push` reads the counter and sends it), `bench/live/ws_load.c` (one thread, epoll), durable commits, 2026-12-13:

| | 1 worker | 3 workers |
|---|---:|---:|
| idle WebSockets held (19,000, one subscription each) | +15.6 MB RSS (0.82 KB each) | |
| one publish to 10,000 subscribers, until all have it | p50 61 ms, p99 133 ms | p50 50 ms, p99 64 ms |
| frames delivered, 10,000 subscribers of one topic | 146,000/s | 207,000/s |
| 5,000 publishes over 100 topics, 10,000 subscribers, 64 in flight | 140,000 frames/s, 1,402 publishes/s | 272,000 frames/s, 2,745 publishes/s |
| one publish to 1,000 subscribers | p50 3.8 ms, p99 6.7 ms (261,000 frames/s) | p50 3.8 ms, p99 4.8 ms |
| one publish to 1 subscriber (commit, fsync, push, frame) | p50 0.08 ms, p99 0.22 ms | p50 0.10 ms, p99 0.22 ms |

Each push is a database transaction on a snapshot (pin, run, unpin), a Pure call, a copy of the state and a `send`: about 5-7 µs per connection on one core, the client included. The 19,000 is the sandbox's file limit (20,000 per process), not the server's.

The feed app end to end (`bench/live/feed.py`, a Python client, 1 worker): 2,000 users follow one author, each with a WebSocket subscribed to its feed; one post reaches all 2,000 sockets in p50 41.6 ms, max 53.1 ms, including the post's durable commit, the fan-out into 2,000 timelines, 2,002 topics published and 2,000 pushes that each check the session, read the timeline and render JSON and HTML. The Python client parsing 2,000 JSON frames is a large part of that.

## Limits and next steps

- Only `--push` connections in the same process group see publications: there is one ring per `pure serve`, so several servers behind a load balancer would need the ring over the network (or the database's commit stream). One node is the deployment target (`docs/db.md`).
- No server-initiated keepalive: an idle WebSocket behind a proxy that drops idle connections needs the client to ping (browsers answer pings but do not send them). A per-connection timer hook (`--every MS FN` over the state) would give heartbeats and also SSE comment lines.
- Server-Sent Events need no new host feature (a GET whose state holds the subscriptions and whose push writes `data:` lines); a framework helper would make them one line.
- Fragmented messages, binary frames and permessage-deflate are not supported.
- Pushes run in the event loop: a push to 10,000 connections holds that worker for about 50 ms. Spreading connections over workers divides it; slicing a long wake list across loop turns would bound it.
- Claims through the channel dispatch and the JSON rendering are too expensive today (over a minute and gigabytes for `channel-key` because it pulls in the user lookup); they are tests until summaries can make callees opaque cheaply.
