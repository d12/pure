# Deploying Pure on AWS: supported topologies and instant deploys

Nat asked (2026-12-15) for a deployment system designed for Pure's backend, Wasm front end and database: a few
supported AWS topologies with explicit tradeoffs between cost and scale, deploys that are essentially instant, and a
decision on whether blue/green still earns its place. This document is that design. The pieces that run on one node or
drive a fleet are built and tested here (against a fake AWS CLI); nothing in it has run on a real AWS account yet, and
provisioning the larger topologies is the next step (below).

## The recommendation, in short

- **A release is a content hash.** `pure version FILES` names it; the same hash is on the health port, in every
  `pure-version` response header, and is the release's name in the S3 release store. Two servers that report the same
  version run the same code, byte for byte. Rolling back means switching back to an earlier hash.
- **Deploys swap code in place.** `pure serve --swap` applies a new release inside the running server on `SIGHUP`: only
  the changed definitions are parsed, checked (all or nothing) and compiled, and each worker switches between two calls.
  Measured: **4 to 6 ms from the signal to every worker answering with the new version**, under load, with no failed
  request and no connection moved (`tests/swap.py`). Rolling back is the same operation, and the code cache already
  holds the old code.
- **A takeover covers what a swap cannot do**: a new `pure` binary, files added or removed, a change to a record the
  host binds, a codec. A new server starts next to the old one and takes over its port (`--takeover`, 15 to 70 ms,
  `docs/deploy.md`). `deploy/activate.sh` picks swap or takeover by itself and goes back to the previous release if
  neither comes up.
- **Schema changes are a separate step that comes first**: `pure migrate` (through the primary when there is one), then
  the code. Neither blue/green nor a swap removes that rule.
- **No blue/green for application releases.** It still has a place for Pure runtime upgrades and new AMIs, done as
  rolling instance replacement. The reasoning is below.
- **Four topologies**, from about $18 a month to about $1,000 a month, are described below. Pick the cheapest one whose
  failure behaviour you can accept. Each step up buys availability first and capacity second.

## What a deploy has to change, and how fast each part goes

| Change | Mechanism | Time on the node | Connections |
|---|---|---|---|
| Definitions in the same files (the usual edit), including the front end's files under the release | **swap**: `SIGHUP`, `--swap` | 1 to 1.3 ms to apply (web app, 2 changed definitions); 4 to 6 ms until the health port confirms every worker | untouched |
| Rollback to any release still on the node | swap | the same; nothing is compiled (code cache) | untouched |
| A file added or removed, a new `pure` binary, a host-bound record, a codec or cached form, `PURE_SWAPS_PER_RESTART` swaps since the last start | **takeover**: `systemctl reload pure` | 15 to 70 ms (`tests/takeover.py`, `tests/deploy-fleet.py`) | the old server drains; keep-alive clients reconnect |
| A table layout | `pure migrate` first (with the server stopped on one node, or `--primary` on a cluster), then the code | proportional to the rows rewritten (9,175 rows in 62 ms, `docs/db-server.md`) | writes to that table wait for the migration |
| The program the primary reruns conflicts with (`--app`) | `pure db deploy` | 3.8 ms on the primary | untouched |
| The OS, the AMI, the instance type | replace the instance (Auto Scaling instance refresh) | minutes | moved by the load balancer's draining |

A swap is the reload path that `pure serve --reload` has used in development since PR 66 (`docs/reload.md`), with
three changes for production. The server never polls or watches files, and only a signal makes it look. A request can
never make it read the files (`pure-want-version` accepts only the live version or one it has already passed). The
health port reports `swap ok` only once every live worker runs the same version, `swap pending` while they differ, and
`swap rejected` when the files were refused, so a deploy script can wait for a definite answer. The release's
`--files` directories (the Wasm front end) are rescanned after the code has gone in, never before, and the old files'
entries stay reachable by hash, so a page that is already open can still load the bytes it named.

**What ships.** The release store (`deploy/publish.sh`) keeps every file once, under its SHA-256. A deploy uploads only
the files whose bytes changed, and each node downloads only the files it does not hold yet (`deploy/fetch.sh`, checked
against the hash). A one-definition change to the feed app sends one file of 87 KB. All of Pure Draw's server is 17
files and 424 KB. For comparison, a container image for a Rails app is hundreds of MB. Shipping individual definitions
rather than whole files would save tens of KB per deploy, which is not worth a second format. The node already parses
only the changed forms, so the cost on the node scales with the size of the edit either way.

**Tests run once.** A test's result is a function of the code it runs (AGENTS.md, Invariants), so `deploy/fleet.sh`
runs `pure test` once on the release before publishing it, and the nodes do not run it again.

## Is blue/green still worth it?

Blue/green runs two full environments and moves traffic from the old one to the new one at the load balancer. Each
reason it became standard practice is weighed against Pure below.

| Why blue/green exists | What Pure does instead | Verdict |
|---|---|---|
| Cutting over atomically, so no request runs a mixture of versions | A swap is atomic per worker: no call runs half old and half new code. Across workers and nodes there is a short window where both versions serve. That is a few ms per node, plus the canary's soak across a fleet. A rolling deploy has the same window. It is safe here because both versions commit through the same read-log validation and table layout checks. | Not needed |
| Instant rollback | The same swap in the other direction: milliseconds, with no recompile and no second fleet kept warm. Blue/green pays for two environments to get this. | Pure is faster and cheaper |
| Smoke-testing the new version in production before it takes traffic | Tests and proofs are exact and run before publishing. `fleet.sh` sends the release to one canary server first and soaks it (`PURE_CANARY_S`, and traps must not rise) before the rest. | Canary yes, second fleet no |
| Immutable servers with no configuration drift | The version is a content hash, reported by every server and on every response. Drift is a version mismatch that a monitor can see exactly. The binary, OS and AMI do change by replacing instances. | Keep immutability for the machine image, not for the release |
| Schema changes | Blue/green never solved these: both colours share one database, so expand-and-contract was always needed. Pure keeps that rule. In addition, a server on an old program stops itself rather than write rows in an old layout (`docs/db-server.md`). | Unchanged |
| Long-lived connections (WebSockets) | A swap keeps every connection, its live state and its topics. Blue/green and takeover both drain them. | Pure is better |
| Fear of the deploy mechanism itself (a long-running process that patches itself) | A real risk, and the reason for three guards. A swap is the same all-or-nothing path as `pure session` and `pure watch`: on any error the store and code stay as they were. The server restarts (takeover) after `PURE_SWAPS_PER_RESTART` swaps (default 100), because the code region only grows (by about 10 KB per worker for an ordinary release: "Memory per swap" below). `activate.sh` falls back to a takeover, and then to the previous release. | Keep the guards |

**Decision:** do not build blue/green for application releases. Releases go out as swap, then takeover, then rollback
on each node, with a canary across nodes. Runtime and AMI upgrades (a new `pure` binary at fleet scale) go out as an
Auto Scaling instance refresh. That is a rolling blue/green at the machine level, and it is the one place where a fresh
process on a fresh machine is the point. At topology 1 and below, a new binary is just a takeover.

One idea for later: since every handler is a pure function, one process could hold two versions and route a
fraction of requests, or a header, to the new one. That would give a canary inside one server, with no second node.
It is not built.

## The topologies

Prices are AWS us-east-1 on-demand list prices as of December 2026, rounded. Check them in the AWS Pricing Calculator
before buying. Savings Plans take 30 to 40% off instances. Throughput figures are **estimates** scaled from the sandbox
measurements (`README.md`: 193,000 req/s for a JSON endpoint with a database read on 4 x86 vCPUs, with the load
generator on the same cores). Real handlers do more work, so plan on 1 to 10% of that until a Graviton run gives real
numbers. Every topology uses Graviton (arm64) and Ubuntu 24.04. TLS terminates at Caddy on the instance (topologies 0
and 1) or at an ALB (topologies 2 and 3). Backups go to S3 (`docs/backup.md`), and no topology needs a NAT gateway:
instances sit in public subnets whose security groups admit only the load balancer or ports 80 and 443, and reach S3
through a free gateway endpoint.

### Topology 0: one small node (about $18/month)

One `t4g.small` (2 vCPUs, burstable, 2 GB), a 20 GB gp3 volume, an Elastic IP, Caddy, and the database in process on
the same disk. Backups ship to S3 every 5 minutes. This is exactly what `make draw-aws` provisions for Pure Draw
(`apps/excalidraw/DEPLOY.md`).

- Cost: instance $12.30, gp3 $1.60, public IPv4 $3.65, S3 cents.
- Capacity: the burst baseline is 20% of the 2 vCPUs. Fine for demos, internal tools and early products, roughly up to
  hundreds of requests per second sustained.
- Failures: if the instance is lost, restore from S3 to a new instance. RPO is up to the backup interval, RTO is
  minutes to an hour, and the process is manual.
- Deploys: swap, takeover for a new binary (`update.sh`), rollback by hash.

### Topology 1: one production node (about $75 to $140/month)

One `c8g.large` or `c8g.xlarge` (2 or 4 vCPUs, not burstable), or `m8g` when the database is larger than about half
the memory. A separate gp3 volume holds `/var/lib/pure`, with daily EBS snapshots and backups to S3 every minute.
Caddy stays in front, so there is no ALB to pay for. One availability zone.

- Cost: c8g.large about $58, or c8g.xlarge about $116. 100 GB gp3 $8, snapshots about $5, IPv4 $3.65.
- Capacity: one node serves every request, and the database runs in process with no network hop for reads or
  commits. This is Pure's fastest configuration per dollar. Estimate thousands to tens of thousands of req/s,
  depending on the handlers.
- Failures: an instance or AZ failure means a restore (as in topology 0) or reattaching the data volume to a new
  instance (minutes). RPO is about 1 minute.
- When to move up: when a single-AZ outage of minutes is no longer acceptable. Capacity is rarely the reason.

### Topology 2: three nodes in three zones (about $230/month)

Three `c8g.large`, one per AZ. Each runs a **database cluster member** (`pure db serve --cluster A,B,C`, synchronous to
1 of 3) and an **application server** on its own local copy (`pure serve --primary A,B,C`). An ALB across the three
sends requests to the application servers, and its health checks use the health port. One machine type, one AMI, one
role.

- Cost: 3 x $58, 3 x 50 GB gp3 $12, ALB about $16 plus LCUs (about $6 at low traffic). Cross-AZ replication costs
  $0.02 per GB of commits per copy.
- Capacity: reads are served from each node's local copy, so they scale with the nodes. Writes all go through the one
  primary: 10,000 to 15,000 commits/s were measured remote in the sandbox (`docs/db-server.md`).
- Failures: losing a node or an AZ costs one third of the capacity and **no acknowledged commit**. Commits are durable
  on 2 of 3 members, and failover took 1.2 to 1.4 s after `kill -9` of the primary (sandbox). The ALB stops sending
  traffic to the dead application server. RPO is 0, and RTO is about 1.5 s for writes and 0 for reads on the
  surviving nodes.
- Deploys: `fleet.sh` swaps the canary and then the other two. `PURE_MIGRATE` and `PURE_DB_DEPLOY` run against the
  cluster first when tables or the primary's program change.
- The tradeoff: the cluster member and the application server compete for the same cores. That is cheaper than
  separate tiers but noisier.

### Topology 3: separate tiers that scale out (about $1,000/month as an example)

- **Database**: a cluster of 3 `m8g.xlarge` (4 vCPUs, 16 GB) in 3 AZs, `--sync 1`, with backups and snapshots.
- **Application servers**: an Auto Scaling group of `c8g.xlarge` across the AZs, at least 2. Each holds a full local
  copy and serves reads locally. A new instance boots from the AMI, copies the database, runs
  `fetch.sh s3://BUCKET/PREFIX` (the `live` pointer) and joins the ALB once its health port says `ok`.
- **Front end**: CloudFront in front of the ALB. Assets have content-addressed URLs and ETags (`docs/assets.md`), so
  the Wasm bundle and static files are cached at the edge without manual invalidation.
- Cost (3 database + 4 application nodes): 3 x about $132 + 4 x $116 + ALB about $40 + gp3 and snapshots about $40 +
  CloudFront (the first 1 TB a month is free) comes to about $950. Read capacity grows with the application group.
- Failures: as in topology 2, and an application server that fails is replaced automatically.
- Deploys: `fleet.sh` with a canary of one, then the whole group at once. Each server is a swap of milliseconds, so the
  whole group switches within one SSM round trip (seconds).

### Beyond topology 3 (not built)

Two limits come from the design, not from missing features. **Writes** go through one primary (no sharding), and
**every application server holds the whole database** on its own disk. Past roughly 15,000 commits/s or a database too
large to copy to every server (hundreds of GB), the next steps would be application servers that read from a nearby
replica instead of a local copy, and tables partitioned across primaries. Both are large pieces of work. Neither is
needed before topology 3 is full.

### Choosing

| | 0 | 1 | 2 | 3 |
|---|---|---|---|---|
| Monthly | ~$18 | ~$75 to $140 | ~$230 | ~$950+ |
| Instances | 1 burstable | 1 | 3 | 3 database + N application |
| AZs | 1 | 1 | 3 | 3 |
| Acknowledged commits lost when a machine dies | up to 5 min of commits | up to 1 min of commits | none | none |
| Time to recover when a machine dies | manual restore | minutes, by hand | about 1.5 s | about 1.5 s |
| Reads scale with | the instance size | the instance size | 3 nodes | the size of the application group |
| Writes | in process | in process (fastest) | one primary, remote | one primary, remote |
| TLS | Caddy | Caddy | ALB | ALB + CloudFront |
| Deploy | swap | swap | canary + swap | canary + swap |

## The deploy pipeline

```
deploy/fleet.sh RELEASE_DIR s3://BUCKET/PREFIX            # from CI, after merge
  1. pure test on the release                    (once; nodes never rerun it)
  2. publish.sh: changed files -> s3://.../files/SHA256, manifest -> s3://.../releases/VERSION
  3. PURE_MIGRATE: pure migrate --primary ...    (tables first; old servers stop writing old layouts)
     PURE_DB_DEPLOY: pure db deploy --primary ... (the primary's rerun program)
  4. canary: SSM -> fetch.sh -> activate.sh (swap | takeover | back), soak PURE_CANARY_S, traps must not rise
  5. the rest at once; then s3://.../live = VERSION (what new instances boot with)
deploy/fleet.sh --rollback VERSION s3://BUCKET/PREFIX     # every server back: swaps, nothing downloaded
```

On one node: `deploy/deploy.sh APP_DIR` (stage, test, activate), `deploy/rollback.sh [VERSION]`, and
`deploy/activate.sh RELEASE_DIR`. Pure Draw's `release.sh` now ends in `activate.sh`, so `update.sh` swaps when only
the app changed and takes over when the binary did.

**Version skew with the front end.** A page that is already open runs the Wasm of the release that served it. After a
deploy, its requests reach the new server. Every response carries `pure-version`, so the client can see that the
server moved on and reload at a safe moment. The framework hook for that (in `framework/ui.js`) is not built yet.
Until it is, API changes between the client and the server must stay compatible for one release, as on any web stack.
The bundle size is unaffected: no deploy machinery ships to the browser.

## Memory per swap

A swap compiles only what changed and appends that code to the worker's code region (1 GB of address space); the old
code stays, because a rollback reuses it and nothing frees code. Everything else a swap allocates is freed or reused.
`python3 tests/swapmem.py [N] [const|lib|both|none]` serves the feed app with 2 workers under a light steady load and
swaps in N releases, reading each worker's memory after every swap (sandbox Xeon, 2026-12-15):

| Release | Code per swap, per worker | Heap per swap, per worker | Signal to `swap ok` |
|---|---|---|---|
| one constant in the app changed (`ttl`, 1 definition, its inlining callers rebuilt) | 8.9 KB | 0 | 2 ms |
| one library function many definitions inline changed (`json.skip-ws`, 14 callers rebuilt) | 13.1 KB | 0 | 2 to 3 ms |
| everything changed (the bound: the whole app compiled again) | 1.8 MB | | |

Over 100 swaps the heap grew 3.1 MB (both workers), the same as 100 steps of the same load with no swap (3.3 MB: the
caches and the database under load), so a swap leaves nothing behind but its code. 100 ordinary swaps cost about
1.1 MB of code per worker; the 1 GB region holds about 90,000 of them. `PURE_SWAPS_PER_RESTART` (100) is therefore far
from any memory limit: it bounds the worst case (100 releases that each rewrite the whole app, 180 MB per worker), and
the takeover it triggers costs about 60 ms. `--metrics` now reports `pure_code_bytes`, `pure_heap_bytes`,
`pure_cache_bytes` and `pure_swaps_total`, so a node's growth can be watched rather than guessed.

Until December 15, 2026, every swap kept the previous text of each file it changed (the comment said definitions pointed
into it; they keep their own copies): about 90 KB per worker per swap of the feed app (`feed.pure` is 99 KB), 12.8 MB
over 60 swaps against 2.0 MB without swaps. A text read but refused (a rejected release) was also kept when the next
release replaced it. Both are freed now.

## Checked here

- `python3 tests/swap.py`: 3 workers with `--db` under 8 keep-alive clients. A swap to B was confirmed by the health
  port 3.9 to 5.6 ms after `SIGHUP` (3 runs). A type-error release was refused (`swap rejected`) while B kept serving.
  The rollback to A was confirmed in 3.5 to 4.9 ms. Over about 50,000 requests per run, none failed, and none
  answered from the old release once the swap was confirmed.
- `python3 tests/deploy-fleet.py`: two servers with `--swap` and a fake aws CLI (S3 in a directory, SSM run locally, a
  fake systemctl that runs the takeover). One changed file was uploaded and downloaded once per node. The canary went
  first and both nodes swapped. A release whose tests fail publishes nothing. `--rollback` swapped both nodes back and
  downloaded nothing. A release that adds a file moved both nodes by takeover in 16 to 18 ms. 13 checks.

## Not done yet, in order

1. **A first run on real AWS** (Nat provisions and authenticates; nothing here creates resources): topology 0 through
   `make draw-aws`, then `systemctl reload` and a swap under load on Graviton.
2. **Provisioning for topologies 1 to 3** in the style of `apps/excalidraw/deploy/aws.pure`: the VPC and subnets per
   AZ, the S3 gateway endpoint, the ALB and target group, the launch template, the Auto Scaling group, the cluster's
   security group and keys, and the instance role with read access to the release store.
3. **The client reload hook** on a `pure-version` change (above), and a measurement of the bundle size it adds.
4. **Two versions in one server** for a canary inside one process (above).
