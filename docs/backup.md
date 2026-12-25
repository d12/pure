# Backups and running Pure on one node

Status: backup export, verification and restore are built (`src/backup.c`, `pure backup`, `make backup-check`) for both kinds of database: the directory that `pure serve --db DIR` keeps (`src/dbstore.c`) and the node log of `src/dbfile.c` (fixtures). The single-node deployment (systemd units, data directory, startup recovery, `--health`) is built and checked end to end against a running server. Shipping backups to object storage is designed but not built: it waits for the external-contracts work, so nothing here touches a cloud account.

## What a backup is

A backup is a logical stream: the database's `(key, value)` pairs in key order, taken from one commit. It is not a copy of the engine's files.

- **Consistent while serving.** Every commit names an immutable tree (`docs/db.md`), so the exporter, a separate process, opens the database read-only, picks a commit and walks its tree while the server keeps appending. Nothing is locked, paused or copied first, and the server does no work for it. For a database directory the exporter rebuilds the chosen commit as the server's recovery would (the checkpoint at or below it, mapped in place, plus the logged commits after it), but takes no lock and never truncates.
- **Independent of the engine's layout.** The node log keeps every old version and the engine's node format; a logical stream is as small as the live data and is readable by any later engine. The format is versioned (`version` in the header) so a reader refuses what it does not understand instead of guessing.
- **Restore is a bulk load.** The input is sorted, so the tree is built bottom-up, level by level, with every node but the last two of a level full: no searches, no splits, then one commit into a new, compact database file.

There are two kinds of file:

| kind | holds | cost to take |
|---|---|---|
| full | every entry of the commit | proportional to the database |
| incremental | exactly the keys whose values differ from its base commit, as puts and deletes, in key order | proportional to what changed |

An incremental is found by walking the base's tree and the new tree together and skipping every subtree they share (the same offset of the same file, which is what path copying leaves behind), the walk of `db_diff` in `src/dbfile.c`. A chain is a full and the incrementals on top of it, each based on the one before. Restoring a chain is one k-way merge in which the newest file wins each key and a delete drops it, followed by one bulk load: the incrementals are never replayed one by one.

**Point in time.** Any commit still in the database can be exported exactly, by number (`--at SEQ`) or by time (`--at-time NS`: the newest commit written at or before that `CLOCK_REALTIME` nanosecond, from the time on each record), so while the database retains its history a restore can reach any commit, not just one that was backed up. Backups give the points that outlive the database file (after compaction or the loss of the disk): restoring a backup directory to `--to SEQ` takes the newest backed-up commit at or below `SEQ`.

**Which commit.** In a directory, the exporter walks the records by header and chain link and hashes only the record it picks; if that one does not check (a commit being appended at that moment), it takes the commit before. A commit's identity in a backup is the hash of its TXN record. A record can be complete in the file a moment before the server's fdatasync covers it, so a backup can, rarely, hold a commit that a crash in that moment then loses; the next backup notices (the base's record is gone or different) and takes a full.

## Integrity

Correctness is the first concern, so a backup is checked end to end, and nothing damaged is ever restored.

1. **Frames.** Records are grouped into frames of about 64 KB, each carrying the BLAKE3 hash of its bytes.
2. **Chain.** A hash chain runs from the header's own hash through every frame header (which holds the frame's hash) into the trailer. A flipped, dropped, reordered, duplicated or truncated byte anywhere fails verification, and the file must end exactly at its trailer.
3. **Records.** Keys must ascend strictly across the whole file and every length must stay inside its frame; frames decode independently (prefix compression restarts at each frame).
4. **State.** The trailer records the state of the database after the file: its key count and the sum, per 64-bit lane mod 2^64, of `BLAKE3(klen, key, value)` over its entries. An incremental computes the new state from its base's in O(changes): subtract the hashes of what it deletes or overwrites, add those of what it puts. Restore recomputes the state over every entry it loads and compares it with the last file's trailer. This checks the restored database against the source database's contents, not just the files against themselves: a file taken against the wrong base, or a bug in the merge, shows up here. Because the sum is a function of the contents only, two backups of equal databases have equal states however they were built (a re-export of a restored database reproduces the source's state exactly).
5. **Links.** An incremental's header names its base: the base's commit number, the hash of the base's root record (which identifies the commit in its database file), and the base's state and count. Restore refuses a chain whose links do not match, so a file cannot be applied to the wrong base, skipped or reordered. Export also refuses `--since` a backup whose commit is no longer in the log.

The additive state is a corruption check, not a defence against someone forging files (sums of hashes admit generalised-birthday collisions); the frame hashes and the chain are BLAKE3 and are the cryptographic check on each file.

Files are written to a temporary name, `fsync`ed, renamed into place and the directory `fsync`ed, so a crash during a backup leaves either the whole file or none of it.

## The format (version 1)

All integers are little-endian. A file is a header, frames, and a trailer frame.

```
header (128 bytes)
  u64 magic          "PUREBAK1"
  u32 version        1
  u32 kind           1 full, 2 incremental
  u64 seq            the commit this backup captures
  u64 base_seq       incremental: the base backup's commit; full: 0
  u64 time_ns        wall clock when it was written
  u64 build          the compiler build that wrote it (informational)
  H   src            the commit's identity: the hash of its root record
  H   base_src       incremental: the base's src
  H   base_state     incremental: the base's state sum
  u64 base_count     incremental: the base's key count
  u64 pad
  H   self           BLAKE3-128 of the 112 bytes above
frame
  u32 nrec           records in this frame (0: the trailer)
  u32 nbytes         payload bytes
  H   hash           BLAKE3-128 of the payload
  payload            nrec records
record
  u8  op             1 put, 2 delete
  varint shared      bytes shared with the previous key of the frame (0 for the first)
  varint suffix_len, suffix bytes
  put only: varint value_len, value bytes
trailer payload (64 bytes, after a frame header with nrec = 0)
  u64 nrec, nframes  totals over the file
  u64 count          keys in the database after this file
  H   state          state sum after this file (two u64 lanes)
  H   chain          chain over the header hash and every frame header
  u64 pad
```

`H` is 16 bytes; varints are LEB128. A full backup holds only puts.

## Commands

```bash
pure backup export DB -o OUT [--at SEQ | --at-time NS] [--since BACKUP]   # one file; --since makes an incremental
pure backup export DB -d DIR [--full-every K] [--keep-fulls K]          # DB: a database directory or a node log file
pure backup verify FILE...                                     # each file on its own
pure backup restore FILE... [-o NEWDBDIR | --fixture NEWLOGFILE]   # a chain, oldest first
pure backup restore -d DIR [--to SEQ] [-o NEWDBDIR | --fixture NEWLOGFILE]   # the chain ending at the newest backup <= SEQ
pure backup list DIR
pure backup import (FILE | -)... -o NEWDBDIR                   # an initial load: entries in any order
```

`import` is the counterpart of `COPY`: it takes entries in any order from files or standard input, laid out as a TXN record's payload without tombstones (`[len][key][len][value]`, 8-byte little-endian lengths, each block zero-padded to 8 bytes), sorts them (a radix sort on the first 8 key bytes, then the ties by key), refuses a key given twice and any malformed entry, and writes a new database directory at commit 1 with compaction's bottom-up builder, nodes 30/32 full, straight into the file without passing through the heap. `bench/db`'s 63M keys load in 27 s (`docs/db.md`, Against Postgres and MySQL).

With `-d`, files are named `SEQ.full.pbk` and `SEQ.inc.pbk` (`SEQ` is the commit, 20 digits). Each export is an incremental on the newest file in the directory unless `K - 1` incrementals already follow the last full (`--full-every K`), the directory is empty, or the base's commit is gone from the log (then it is a full, with a warning). An export when the newest backup already holds the current commit does nothing. `--keep-fulls K` deletes, after writing a full, every file older than the `K`-th newest full, so `K` complete chains remain. A restore with `-d` follows each incremental's base link in its header back to a full, so a stray file cannot join a chain. `restore` without an output verifies the chain completely (merge and state check) and writes nothing. `-o DIR` writes a new database directory: one checkpoint carrying the backup's commit number, so the server continues the sequence (`pure serve --db DIR`). `--fixture FILE` writes a node log instead, which a test names with `(fixture name "FILE")`: a production backup becomes a test's start state, with read-set selection (`docs/db.md`). Neither overwrites an existing database.

## Checked end to end

`pure serve lib/bytes.pure framework/http.pure examples/db.pure main --frame http.framer --db DIR --workers 2 --health-port 8081` with 700 creates and 100 deletes over HTTP: a full backup taken while requests were writing (it captured commit 300), incrementals at 700 and 800, `--at-time` picked commit 600 (the time taken after the 600th create), `restore -d -o NEWDIR` and `--fixture` both reproduced the source's state hash, a full export of the restored directory and of the source at commit 800 had the same state, and a server on the restored directory answered the same users and continued at commit 801. A backup into the old directory then took a full (the base's record is not in the restored database).

## Measurements

Sandbox Xeon (Intel Xeon @ 2.10 GHz, 4 vCPUs, KVM, x86-64 Linux), gcc 13 -O2, one run each (the sandbox varies by up to 2x).

`make backup-check` (`tests/backup-check.c`): 1,000,000 keys (`user/` plus 8 hex digits, JSON values of about 28 bytes) committed to a node log in transactions of 1,000, then 5 rounds of about 35,000 changes each (overwrites, deletes and inserts in the ratio 4:1:2), each round its own commits.

| step | result |
|---|---|
| full backup, 1M keys | 35.6 MB, 259 ms (137 MB/s, 259 ns/key) |
| incremental, about 33,000 changed keys | 0.9 MB, 34 to 67 ms (1 to 2 µs per changed key) |
| restore of a chain of 1 to 6 files, 1M keys | 283 to 393 ms (merge, bulk load and state check; about 300 ns/key) |
| verify a whole chain without loading | 341 ms |
| write the restored tree as a new log, with fdatasync | 99.5 MB (the source log with every version: 533 MB), 696 ms |

Every prefix of the chain restored to a database equal to the log's own root at that commit (`db_diff` of the two is empty, and the tree invariants hold); the last one also survived a write to a new log and a reopen. Damage: 240 random single-bit flips and 60 random truncations across the six files, a chain with a link skipped, a reordered chain and a lone incremental were all refused.

Against PostgreSQL 16 on the same machine and data (a `kv(k text primary key, v text)` table of the same 1M pairs, `fsync=on`, local socket):

| | Pure | PostgreSQL 16 |
|---|---:|---:|
| export, uncompressed | 0.26 to 0.39 s, 35.6 MB, checksummed | `pg_dump -Fc -Z0`: 0.26 s, 47.9 MB |
| export, compressed | not built yet | `pg_dump -Fc -Z6`: 0.62 s, 8.8 MB |
| restore into a new database, durable | 0.60 to 0.63 s (load 0.29 s, write and fdatasync 0.30 s), verified against the source's state | `pg_restore`: 1.0 to 1.24 s; `-j 4`: 1.29 s |
| incremental | about 35,000 changes in 34 to 67 ms | none in `pg_dump` (physical incrementals need `pg_basebackup` 17 and WAL archiving) |

Commands: `build/backup-check 1000000 /tmp`; `pure backup export backup-check.db -o x.pbk --at 1000` and `pure backup restore x.pbk -o r.db`; `pg_dump -h /tmp/pg -Fc -Z{0,6}` and `pg_restore -h /tmp/pg [-j 4] -d r`.

## Running Pure on one node

The target is one EC2 instance, Graviton4 (`c8g`, `m8g` or `r8g`, sized so the live database fits in memory: the database is read in place through the page cache), with one database and no replicas.

### Files

```
/usr/local/bin/pure          the static binary (make arm64: no shared libraries, no runtime)
/srv/pure/app/*.pure         the program
/var/lib/pure/               the data directory: its own EBS gp3 volume, ext4 or xfs, mounted noatime
  data                       the database (owned by the storage engine; append-only, recovers on open)
  backups/                   SEQ.full.pbk, SEQ.inc.pbk
/var/cache/pure/             PURE_CACHE: compiled code, safe to delete
```

The data directory lives on its own volume so it can be snapshotted, resized and moved to a new instance on its own.

### Units (`deploy/`)

- `pure.service` (now `Type=notify`, started through `deploy/pure-serve`; `docs/deploy.md`) runs `pure serve /srv/pure/app/*.pure main --frame http.framer --trap http.trap --db /var/lib/pure --workers $PURE_WORKERS --health-port 8081 --port 8080` (install.sh copies `lib/bytes.pure` and `framework/http.pure` beside the app) as an unprivileged `pure` user with a hardened sandbox (no new privileges, read-only system, writes only to the data and cache directories). `Restart=always`; the database recovers on open, so a restart after a crash needs no step from anyone.
- `pure-backup.service` and `pure-backup.timer` run `pure backup export /var/lib/pure -d /var/lib/pure/backups --full-every 24 --keep-fulls 7` every 5 minutes, as a separate process at low CPU and IO priority. It only reads the database, so it never blocks or slows a commit beyond the IO it costs, and a failure of the backup never touches the server.

### Startup recovery

Recovery is the storage engine's open: it finds the last complete commit and truncates a torn tail (`docs/db.md`). Nothing else has to run before serving. A database that cannot be opened at all (lost or damaged volume) is restored from backups:

```bash
systemctl stop pure
pure backup restore -d /var/lib/pure/backups -o /var/lib/restored   # verified before anything is written
mv /var/lib/pure/data /var/lib/pure/data.damaged; mv /var/lib/restored/data /var/lib/pure/data
systemctl start pure
```

A restored database continues the backup's commit numbers and its chain: a commit is named by the hash of the record it was written as, which the superblock keeps across checkpoints, restarts and restores, so the next export is an incremental again (before December 25, 2026 every clean restart or restore cost a full). Compaction does not carry over the names of the commits it copies, so an export whose base was compacted away is a full. The server holds an exclusive lock on `DIR/data`, so a restore always writes a new directory.

Because the log is append-only and recovers to its last complete commit, a crash-consistent EBS snapshot of the data volume is also a valid backup, and the cheapest one to restore on AWS (a new volume from the snapshot, mounted, opened). Logical backups remain the portable, verifiable copy that outlives the account, the volume and the engine's format.

### Health, stopping and deploys

The health port, metrics, graceful stops, zero-downtime deploys (`deploy/deploy.sh`, `systemctl reload pure`), supervision and connection limits are in `docs/deploy.md`. Backup freshness is checked separately, from the newest file in `backups/` (`pure backup list`), so a backup problem raises an alert without taking the only node out of service.

## Shipping backups to object storage

Backups leave the machine through S3 with the runtime's own HTTPS client and SigV4 signer (`src/client.c`, `src/tls.c`, `src/sign.c`; no AWS CLI on the node):

```
pure backup ship DIR https://BUCKET.s3.REGION.amazonaws.com/PREFIX [--ca FILE]
pure backup fetch https://BUCKET.s3.REGION.amazonaws.com/PREFIX DIR [--to COMMIT] [--all] [--ca FILE]    # then: pure backup restore -d DIR -o NEWDB
```

- Files are immutable once renamed, so shipping is upload-only: `ship` lists the prefix from `DIR`'s oldest file on (ListObjectsV2, every page; what the bucket keeps beyond that costs nothing) and uploads every file in `DIR` that the bucket lacks, oldest first, so a base always arrives before the incrementals on top of it, and it stops at the first failure for the same reason. Object key: `PREFIX/SEQ.kind.pbk`, the same name. Running it again uploads nothing.
- A file moves in parts of 16 MB: a larger one is a multipart upload, which S3 shows as an object only once it is complete, so memory stays at a part or two whatever the size. A bucket lifecycle rule should abort incomplete uploads after a day.
- Each upload carries the bytes' SHA-256 as `x-amz-checksum-sha256`, so S3 refuses a damaged transfer; the BLAKE3 checks inside the file are verified again on every restore.
- Every call here is idempotent (a PUT of the same immutable bytes, a GET, a list), so failures and 5xx/429 answers are retried up to five times with backoff.
- Keys: the EC2 instance role through IMDSv2 (temporary keys, refreshed before they expire), or `AWS_ACCESS_KEY_ID` / `AWS_SECRET_ACCESS_KEY` / `AWS_SESSION_TOKEN`. The region comes from the host name or `AWS_REGION`.
- `deploy/pure-backup-ship.service` runs `ship` after every successful backup (`OnSuccess=` on `pure-backup.service`, which itself keeps `PrivateNetwork=yes`) when `/etc/pure/backup.env` sets `PURE_BACKUP_URL`.
- `fetch` downloads what a restore needs and `DIR` lacks: the newest full (at or below `--to`) and every incremental after it; `--all` takes every file. 16 processes share the parts of all files, so a big full and a day of small incrementals both come at the network's speed. Files appear under their name only once all of them are complete.
- Checked by `tests/services.sh` against the HTTPS S3 stand-in (`tests/fakes.py`, which verifies each SigV4 signature with botocore and each checksum): ship, ship again (nothing uploaded), fetch, a paged listing, the newest chain, a chain up to a commit, parts both ways, keys from a stand-in instance-metadata service, and a restore from the fetched copy. Not yet run against AWS itself.

Still to set up on the AWS side, as designed: a bucket with versioning and Object Lock in compliance mode for the retention period, so neither a bug nor a stolen credential on the node can delete or overwrite backups; an instance role that may only `PutObject` and `ListBucket` under its prefix (restore uses a different role); lifecycle rules that move fulls and incrementals to a colder class after 30 days and expire them chain by chain; and a periodic drill that fetches and restores the newest chain on a scratch machine.

## Limits and next steps

- **Incrementals from a directory** diff two rebuilt roots; they share the checkpoint's mapped nodes, so the walk costs the commits replayed since the checkpoint plus the changes. Reading the TXN records between the two commits instead would cost only the changes.
- **No compression.** Files are 35.6 MB for 1M keys where `pg_dump -Z6` writes 8.8 MB. An in-tree block compressor per frame (frames are already independent) is the next step; it matters for storage and transfer cost, not for correctness.
- **Restore needs no memory of its own.** Restoring into a directory writes each node into the file as soon as it is full, children first, so it holds one path of the tree and an 8 MB record; the checkpoint and superblock that name the tree are written only after the state check passes. 14 million keys (a 297 MB backup, sandbox Xeon): 4.6 s and 295 MB resident, which is the mapped backup file, against 7.2 s and 1.8 GB before. `--fixture` still builds the tree in memory.
- **Single-threaded.** Export and restore use one core. Frames decode independently and subtrees are independent, so both parallelise by key range.
- **No wall-clock point in time** until the engine's records carry commit times.
