#!/usr/bin/env python3
"""apps/excalidraw/deploy/aws.pure against a fake aws CLI: an empty account (everything created), a rerun (nothing
created, an update sent), a stopped instance, a domain in a Route 53 zone, and failures (not signed in, a bucket name
taken, the install failing on the instance).  The fake keeps the account in a JSON file and logs every call; the
script SSM would run is checked with sh -n.  Run from the repository root: python3 tests/excalidraw-aws.py"""
import json, os, subprocess, sys, tempfile, threading, http.server

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PURE = os.environ.get("PURE", os.path.join(ROOT, "build/pure"))
FAKE = r'''#!/usr/bin/env python3
import json, os, sys
d = os.environ["FAKE_AWS"]; st = json.load(open(d + "/state.json"))
a = sys.argv[1:]; open(d + "/calls.log", "a").write(json.dumps(a) + "\n")
def opt(n, dflt=None): return a[a.index(n) + 1] if n in a else dflt
def save(): json.dump(st, open(d + "/state.json", "w"))
def out(s): print(s); save(); sys.exit(0)
def err(s, code=254): sys.stderr.write(s + "\n"); save(); sys.exit(code)
if st.get("signed_out") and a[:1] != ["configure"]: err("Unable to locate credentials. You can configure credentials by running \"aws configure\".", 253)
cmd = tuple(a[:2])
if cmd == ("configure", "get"): out(st.get("cfg_region", ""))
if cmd == ("sts", "get-caller-identity"): out("123456789012")
if cmd == ("s3api", "head-bucket"):
    b = opt("--bucket")
    if b in st.get("foreign_buckets", []): err("An error occurred (403) when calling the HeadObject operation: Forbidden")
    if b in st.setdefault("buckets", []): out("")
    err("An error occurred (404) when calling the HeadBucket operation: Not Found")
if cmd == ("s3api", "create-bucket"): st["buckets"].append(opt("--bucket")); out("")
if cmd[0] == "s3api": out("")
if cmd == ("iam", "get-role"):
    if opt("--role-name") in st.setdefault("roles", []): out("{}")
    err("An error occurred (NoSuchEntity) when calling the GetRole operation: The role cannot be found.")
if cmd == ("iam", "create-role"): json.loads(opt("--assume-role-policy-document")); st["roles"].append(opt("--role-name")); out("{}")
if cmd == ("iam", "put-role-policy"): json.loads(opt("--policy-document")); st["policy"] = opt("--policy-document"); out("")
if cmd == ("iam", "attach-role-policy"): out("")
if cmd == ("iam", "get-instance-profile"):
    p = st.setdefault("profiles", {}).get(opt("--instance-profile-name"))
    if p is None: err("An error occurred (NoSuchEntity) when calling the GetInstanceProfile operation: Instance Profile x cannot be found.")
    out("\t".join(p) if p else "")
if cmd == ("iam", "create-instance-profile"): st["profiles"][opt("--instance-profile-name")] = []; st["profile_new"] = 1; out("{}")
if cmd == ("iam", "add-role-to-instance-profile"): st["profiles"][opt("--instance-profile-name")].append(opt("--role-name")); out("")
if cmd == ("ec2", "describe-vpcs"): out(st.get("vpc", "None"))
if cmd == ("ec2", "create-default-vpc"): st["vpc"] = "vpc-1"; out("vpc-1")
if cmd == ("ec2", "describe-security-groups"): out(st.get("sg", "None"))
if cmd == ("ec2", "create-security-group"): st["sg"] = "sg-1"; out("sg-1")
if cmd == ("ec2", "authorize-security-group-ingress"):
    p = json.loads(opt("--ip-permissions"))[0]; k = "%s/%s" % (p["FromPort"], "v6" if "Ipv6Ranges" in p else "v4"); rules = st.setdefault("rules", [])
    if k in rules: err("An error occurred (InvalidPermission.Duplicate) when calling the AuthorizeSecurityGroupIngress operation: the specified rule already exists")
    rules.append(k); out("")
if cmd == ("ssm", "get-parameter"): out("ami-arm" if "/arm64/" in opt("--name") else "ami-amd")
if cmd == ("ec2", "describe-instances"): out("i-1\t" + st["instance"] if st.get("instance") else "")
if cmd == ("ec2", "run-instances"):
    if st.pop("profile_new", 0): err("An error occurred (InvalidParameterValue) when calling the RunInstances operation: Value (pure-draw-node) for parameter iamInstanceProfile.name is invalid. Invalid IAM Instance Profile name")
    json.loads(opt("--block-device-mappings")); st["instance"] = "pending"; st["launch"] = a; out("i-1")
if cmd == ("ec2", "start-instances"): st["instance"] = "pending"; out("")
if cmd == ("ec2", "wait"):
    if a[2] == "instance-running": st["instance"] = "running"
    out("")
if cmd == ("ec2", "describe-addresses"): out("\t".join(st["eip"]) if st.get("eip") else "None")
if cmd == ("ec2", "allocate-address"): st["eip"] = ["eipalloc-1", "203.0.113.7", "None"]; out("eipalloc-1\t203.0.113.7")
if cmd == ("ec2", "associate-address"): st["eip"][2] = opt("--instance-id"); out("")
if cmd == ("route53", "list-hosted-zones"): out("\n".join("%s\t%s" % tuple(z) for z in st.get("zones", [])))
if cmd == ("route53", "change-resource-record-sets"): st["record"] = json.loads(opt("--change-batch")); out("{}")
if cmd == ("ssm", "describe-instance-information"):
    st["pings"] = st.get("pings", 0) + 1; out("Online" if st["pings"] > 1 else "None")
if cmd == ("ssm", "send-command"):
    p = json.loads(opt("--parameters")); st["script"] = p["commands"][0]; st["polls"] = 0; out("cmd-%d" % len(st.setdefault("sent", [0])))
if cmd == ("ssm", "get-command-invocation"):
    q = opt("--query")
    if q == "Status":
        st["polls"] += 1
        if st["polls"] == 1: err("An error occurred (InvocationDoesNotExist) when calling the GetCommandInvocation operation:")
        out("InProgress" if st["polls"] < 3 else ("Failed" if st.get("install_fails") else "Success"))
    out("install log tail" if q == "StandardOutputContent" else "make: *** [all] Error 2")
err("fake aws: no such command " + " ".join(a), 252)
'''

class Ok(http.server.BaseHTTPRequestHandler):
    def do_GET(self): self.send_response(200); self.end_headers(); self.wfile.write(b"ok")
    def log_message(self, *a): pass

def run(d, state, extra=()):
    json.dump(state, open(d + "/state.json", "w"))
    open(d + "/calls.log", "w").close()
    env = dict(os.environ, FAKE_AWS=d, PATH=d + ":" + os.environ["PATH"]); env.pop("AWS_REGION", None); env.pop("AWS_DEFAULT_REGION", None)
    p = subprocess.run([PURE, "run", "lib/bytes.pure", "lib/json.pure", "lib/sys.pure", "apps/excalidraw/deploy/aws.pure", "dp.main",
                        "--check", URL, *extra], cwd=ROOT, env=env, capture_output=True, text=True, timeout=120)
    calls = [json.loads(l) for l in open(d + "/calls.log") if l.strip()]
    return p, json.load(open(d + "/state.json")), calls

fails = 0
def check(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else "  " + detail)); fails += 0 if ok else 1

srv = http.server.HTTPServer(("127.0.0.1", 0), Ok); threading.Thread(target=srv.serve_forever, daemon=True).start()
URL = "http://127.0.0.1:%d/" % srv.server_port
with tempfile.TemporaryDirectory() as d:
    open(d + "/aws", "w").write(FAKE); os.chmod(d + "/aws", 0o755)
    open(d + "/sleep", "w").write("#!/bin/sh\nexit 0\n"); os.chmod(d + "/sleep", 0o755)  # pauses are the fake's to skip
    made = lambda calls: [c[1] for c in calls if c[1].startswith(("create", "run-instances", "allocate", "add-role"))]

    p, st, calls = run(d, {})
    check("empty account: deploys", p.returncode == 0, p.stderr + p.stdout)
    check("empty account: region from the CLI's config, else us-east-1", all(c[-1] == "us-east-1" for c in calls if "--region" in c))
    check("empty account: creates bucket, role, profile, VPC, group, instance, address", made(calls) ==
          ["create-bucket", "create-role", "create-instance-profile", "add-role-to-instance-profile", "create-default-vpc", "create-security-group", "run-instances", "run-instances", "allocate-address"], str(made(calls)))
    check("run-instances retried while the new profile propagates", [c[1] for c in calls].count("run-instances") == 2)
    check("bucket named by account and region, private and versioned", st["buckets"] == ["pure-draw-backups-123456789012-us-east-1"]
          and any(c[1] == "put-public-access-block" for c in calls) and any(c[1] == "put-bucket-versioning" for c in calls))
    check("role may put and list under draw/ only", '"s3:PutObject","Resource":"arn:aws:s3:::pure-draw-backups-123456789012-us-east-1/draw/*"' in st["policy"] and "s3:DeleteObject" not in st["policy"])
    check("security group: 80 and 443 on IPv4 and IPv6, no 22", sorted(st["rules"]) == ["443/v4", "443/v6", "80/v4", "80/v6"])
    la = st["launch"]
    check("t4g.small on the arm64 Ubuntu image, IMDSv2, 20 GB gp3", la[la.index("--instance-type") + 1] == "t4g.small" and la[la.index("--image-id") + 1] == "ami-arm"
          and "HttpTokens=required" in la[la.index("--metadata-options") + 1] and '"VolumeSize":20' in la[la.index("--block-device-mappings") + 1])
    check("Elastic IP associated with the instance", st["eip"] == ["eipalloc-1", "203.0.113.7", "i-1"])
    script = st["script"]
    check("install on the instance with the sslip.io name and the bucket", "DOMAIN='203.0.113.7.sslip.io'" in script
          and "S3='https://pure-draw-backups-123456789012-us-east-1.s3.us-east-1.amazonaws.com/draw'" in script and "install.sh" in script)
    check("the instance's script is valid sh", subprocess.run(["sh", "-n"], input=script, text=True).returncode == 0)
    check("prints the site", "Pure Draw is live at " + URL in p.stdout, p.stdout)

    p2, st2, calls2 = run(d, dict(st, pings=0))
    check("rerun: creates nothing", p2.returncode == 0 and made(calls2) == [], str(made(calls2)) + p2.stderr)
    check("rerun: sends the install/update again", any(c[1] == "send-command" for c in calls2))
    check("rerun: rules already there are fine", sum(c[1] == "authorize-security-group-ingress" for c in calls2) == 4)

    p3, st3, calls3 = run(d, dict(st2, instance="stopped", pings=0))
    check("stopped instance is started", p3.returncode == 0 and any(c[1] == "start-instances" for c in calls3), p3.stderr)

    p4, st4, calls4 = run(d, dict(st2, pings=0, zones=[["/hostedzone/Z9", "example.com."], ["/hostedzone/Z1", "draw.example.com."]]), ["--domain", "app.draw.example.com", "--region", "eu-west-1"])
    rec = st4.get("record", {}).get("Changes", [{}])[0].get("ResourceRecordSet", {})
    zone = [c for c in calls4 if c[1] == "change-resource-record-sets"]
    check("domain in a zone: A record upserted in the closest zone", rec.get("Name") == "app.draw.example.com" and rec.get("ResourceRecords") == [{"Value": "203.0.113.7"}]
          and zone and zone[0][zone[0].index("--hosted-zone-id") + 1] == "/hostedzone/Z1", str(st4.get("record")))
    check("--region is used for every call", all(c[c.index("--region") + 1] == "eu-west-1" for c in calls4 if "--region" in c))
    check("eu-west-1 bucket gets a LocationConstraint", any(c[1] == "create-bucket" and "LocationConstraint=eu-west-1" in c for c in calls4))

    p5, _, calls5 = run(d, {"signed_out": 1})
    check("not signed in: stops at once, says so", p5.returncode == 1 and "is the terminal authenticated" in p5.stderr and len(calls5) == 2, p5.stderr)
    p6, _, _ = run(d, {"foreign_buckets": ["pure-draw-backups-123456789012-us-east-1"]})
    check("bucket name taken elsewhere: stops, suggests --name", p6.returncode == 1 and "--name" in p6.stderr, p6.stderr)
    p7, _, _ = run(d, dict(st2, pings=0, install_fails=1))
    check("install fails on the instance: shows its log, exit 1", p7.returncode == 1 and "make: *** [all] Error 2" in p7.stderr and "install log tail" in p7.stdout, p7.stderr)
    p8, _, _ = run(d, dict(st2, pings=0), ["--ref", "main; rm -rf /"])
    check("a ref with spaces or quotes is refused", p8.returncode == 1 and "may not hold" in p8.stderr, p8.stderr)
srv.shutdown()
print("all passed" if not fails else "%d failed" % fails); sys.exit(1 if fails else 0)
