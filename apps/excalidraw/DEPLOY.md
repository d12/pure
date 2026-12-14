# Deploying Pure Draw on AWS

One small EC2 instance runs everything: the Pure server (`pure serve`, all workers), the database (a directory on
the instance's disk), and Caddy in front for HTTPS. Backups go to S3 every 5 minutes. There is no load balancer, RDS,
container service or CDN: a drawing room is a few KB per element, and one instance serves tens of thousands of
requests per second.

Estimated cost in us-east-1, on demand: t4g.small $0.0168/h (about $12.30/month), its public IPv4 address
$0.005/h (about $3.65/month), 20 GB gp3 about $1.60/month, S3 a few cents. About $18/month in all.

## One command

With the `aws` CLI installed and signed in (any of its usual ways: `AWS_ACCESS_KEY_ID`/`AWS_SECRET_ACCESS_KEY`,
`AWS_PROFILE`, `aws sso login`), from a checkout of this repository:

```sh
make draw-aws                                   # or: make draw-aws ARGS="--domain draw.example.com --region eu-west-1"
```

That builds Pure and runs `apps/excalidraw/deploy/aws.pure`, a Pure program (`pure run`) that drives the CLI. It looks
up each resource below by name and creates only what is missing, so running it again is the update:

1. S3 bucket `pure-draw-backups-ACCOUNT-REGION`: public access blocked, versioning on.
2. IAM role and instance profile `pure-draw-node`: `s3:PutObject` and `s3:ListBucket` under `draw/` only, plus
   `AmazonSSMManagedInstanceCore`.
3. Security group `pure-draw` in the default VPC (created if the account has none): 80 and 443 open, no SSH.
4. Instance tagged `pure-draw`: Ubuntu 24.04 arm64, t4g.small, 20 GB encrypted gp3, IMDSv2 only (started if stopped).
5. Elastic IP tagged `pure-draw`, associated with the instance.
6. The name: `--domain` (its A record is set when a Route 53 zone in the account holds it; otherwise point it at the
   printed IP yourself), else `IP.sslip.io`.
7. Over SSM Run Command (no SSH, no keys): clone or fetch `--ref` (default `main`) into `/opt/pure`, then the first
   time `install.sh`, after that a rebuild and a zero-downtime release (with rollback). The first install compiles
   AWS-LC and takes 15-25 minutes; the command reports progress every minute and prints the log's tail.
8. Checks that `https://NAME/` answers 200, then prints the address.

Options: `--region` (else `AWS_REGION`, `AWS_DEFAULT_REGION`, the CLI's configured region, us-east-1), `--domain`
(or `PURE_DRAW_DOMAIN`), `--name` (prefix of every resource; default `pure-draw`), `--type` (default `t4g.small`;
an x86 type picks the amd64 image), `--ref`, `--repo`. The credentials need rights to create the resources above
(an administrator, or EC2, S3, IAM, SSM and Route 53 full access). `tests/excalidraw-aws.py` runs it against a fake
CLI: an empty account, a rerun, a stopped instance, a Route 53 domain and its failure paths.

To remove everything: terminate the instance, release the Elastic IP, then delete the security group, the instance
profile and role, and (once you no longer want the backups) the bucket.

## The same by hand, in the AWS console

### Checklist

1. **S3 bucket** for backups, e.g. `pure-draw-backups-<something unique>`, in the instance's region.
   - Block all public access (the default). Turn on versioning.
   - Optional, recommended: Object Lock (compliance mode, e.g. 30 days), so nothing on the instance can delete or
     overwrite a backup; and a lifecycle rule moving objects to Glacier Instant Retrieval after 30 days and
     expiring them after 180.
2. **IAM role** for the instance (trusted entity: EC2), e.g. `pure-draw-node`, with this inline policy (replace
   `BUCKET`):
   ```json
   {"Version": "2012-10-17", "Statement": [
     {"Effect": "Allow", "Action": "s3:PutObject", "Resource": "arn:aws:s3:::BUCKET/draw/*"},
     {"Effect": "Allow", "Action": "s3:ListBucket", "Resource": "arn:aws:s3:::BUCKET",
      "Condition": {"StringLike": {"s3:prefix": "draw/*"}}}]}
   ```
   Add the managed policy `AmazonSSMManagedInstanceCore` if you want to reach the instance through Session Manager
   instead of SSH. The role cannot read or delete backups: restores use your own credentials.
3. **Security group** `pure-draw`: inbound TCP 80 and 443 from anywhere (IPv4 and IPv6); TCP 22 from your own IP
   only (skip it if you use Session Manager). Ports 8080 (the server) and 8081 (health) stay closed: Caddy talks to
   them on localhost. Outbound: all (the default).
4. **Instance**: Ubuntu Server 24.04 LTS, **64-bit (Arm)**, type **t4g.small** (2 vCPU Graviton, 2 GB), 20 GB gp3
   root volume, the security group and IAM role above, IMDSv2 required (the default). Your key pair, or none with
   Session Manager.
   - An x86 instance (t3.small) works the same way: everything is built on the instance itself.
   - t4g.micro (1 GB) also works for a demo, but building AWS-LC on it is slow; use small, at least for the first
     install.
5. **Elastic IP**: allocate one and associate it with the instance, so the address survives stops.
6. **DNS**: an A record (e.g. `draw.example.com`) to the Elastic IP, and an AAAA record if you gave the instance
   IPv6. No domain yet? Use `ELASTIC-IP.sslip.io` (e.g. `3.80.12.34.sslip.io`): it resolves to that IP and Let's
   Encrypt issues certificates for it.
7. **Install**, on the instance (SSH or Session Manager), once DNS resolves to it:
   ```sh
   sudo apt-get update && sudo apt-get install -y git
   git clone https://github.com/d12/pure && cd pure
   sudo sh apps/excalidraw/deploy/install.sh draw.example.com https://BUCKET.s3.REGION.amazonaws.com/draw
   ```
   It installs build tools and Caddy, builds Pure (the first build compiles AWS-LC: several minutes on a
   t4g.small), runs the app's tests, starts `pure.service` and the backup timer, and gets the certificate. The same
   command can also go in the instance's user data (as `#!/bin/sh` with `cd /root`), if DNS is ready before launch.
8. **Check**: open `https://draw.example.com`, draw something, press Share, open the room link in a second
   browser. On the instance: `printf '\n' | nc -q1 127.0.0.1 8081` prints the health line (`ok ...`);
   `journalctl -u pure -f` shows the server's log; `systemctl list-timers pure-backup.timer` the next backup, and
   after 5 minutes the bucket has a `draw/...full.pbk` object.

## Updates

```sh
cd ~/pure && sudo sh apps/excalidraw/deploy/update.sh
```

Pulls the checked-out branch (`main`), rebuilds Pure, builds a new release under `/srv/pure/releases/VERSION`, runs its tests, and switches
with a zero-downtime takeover (`systemctl reload pure`: the new server starts beside the old one, which finishes
its requests). If the health check does not show the new version, it switches back to the previous release.
Open rooms reconnect by themselves and resume from their last sequence.

## Where things are

| | |
|---|---|
| `/srv/pure/app` | The current release (symlink): the server's `.pure` files and `ui/` (the browser files). |
| `/var/lib/pure/data` | The database (one append-only file plus checkpoints). |
| `/var/lib/pure/backups` | Local backups (fulls and incrementals); shipped to S3 after each one. |
| `/etc/pure/serve.env`, `backup.env` | Workers and ports; the bucket URL. |
| `/etc/caddy/Caddyfile` | HTTPS and the proxy to 127.0.0.1:8080 (WebSockets pass through). |
| `/run/pure/metrics.prom` | Prometheus text metrics, rewritten every 5 s. |

## Restore drill

On any machine with Pure built and credentials that may read the bucket:

```sh
pure backup fetch https://BUCKET.s3.REGION.amazonaws.com/draw /tmp/b
pure backup restore -d /tmp/b -o /tmp/restored      # verified against the backup's state hash before writing
```

To restore on the instance: `systemctl stop pure`, move `/var/lib/pure/data` aside, move `/tmp/restored/data` into
its place (owned by `pure`), `systemctl start pure`. An EBS snapshot of the volume is also a valid backup (the log
recovers to its last complete commit).

## Not done, by choice

One instance is one point of failure: if it dies, restore the newest backup on a new one (minutes of drawing lost
at most). The database can run as a primary with replicas (`docs/db-server.md`) when that matters. Rooms are
private only by their unguessable 12-character link; there are no accounts.
