#!/usr/bin/env python3
"""
peers.py - reference app for bsub --every-host, stdlib only.

One copy runs on every host of the job. The head listens, the others
connect and tell who they are: rank, host, pid, cgroup. The head
prints the roster, checks it, and every copy exits.

Roles:
  --role env    rank from LL_HOST_RANK, head is rank 0 (torchrun style)
  --role join   the copy on LL_HEAD_HOST is the head and gives ranks
                in arrival order (Ray/Dask style, own protocol)

Failure knobs, applied after the rendezvous:
  --fail N      rank N exits 1
  --hang N      rank N never exits
  --sleep S     every other rank sleeps S seconds before exiting

Environment: LL_HEAD_HOST, LL_NHOSTS, LL_HOST_RANK (env role only).
Run by hand by setting them yourself on each host.
"""
import argparse
import json
import os
import socket
import sys
import time


def short(name):
    return name.split(".")[0]


def my_cgroup():
    """the cgroup v2 line, 0::<path>"""
    try:
        with open("/proc/self/cgroup") as f:
            lines = f.read().split("\n")
    except OSError as e:
        return "error: %s" % e
    for line in lines:
        if line.startswith("0::"):
            return line[3:]
    return "none"


def me(rank):
    return {"rank": rank, "host": short(socket.gethostname()),
            "pid": os.getpid(), "cgroup": my_cgroup()}


def env_int(name):
    v = os.environ.get(name)
    if v is None:
        sys.exit("peers: %s not set" % name)
    return int(v)


def head(args, nhosts):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("", args.port))
    srv.listen(nhosts)
    srv.settimeout(args.timeout)

    roster = [me(0)]
    next_rank = 1
    while len(roster) < nhosts:
        try:
            conn, addr = srv.accept()
        except socket.timeout:
            print("peers: head timeout, %d of %d joined"
                  % (len(roster), nhosts), flush=True)
            return None, 1
        f = conn.makefile("rw")
        peer = json.loads(f.readline())
        if args.role == "join":
            peer["rank"] = next_rank
            next_rank += 1
        f.write(json.dumps({"rank": peer["rank"]}) + "\n")
        f.flush()
        conn.close()
        roster.append(peer)

    srv.close()
    roster.sort(key=lambda p: p["rank"])
    for p in roster:
        print("peers: rank=%d host=%s pid=%d cgroup=%s"
              % (p["rank"], p["host"], p["pid"], p["cgroup"]), flush=True)

    ranks = [p["rank"] for p in roster]
    if ranks != list(range(nhosts)):
        print("peers: bad ranks %s" % ranks, flush=True)
        return 0, 1

    print("peers: %d hosts ok" % nhosts, flush=True)
    return 0, 0


def worker(args, rank, head_host):
    deadline = time.time() + args.timeout
    while True:
        try:
            conn = socket.create_connection((head_host, args.port), 5)
            break
        except OSError:
            if time.time() > deadline:
                print("peers: cannot reach head %s:%d"
                      % (head_host, args.port), flush=True)
                return None, 1
            time.sleep(1)

    f = conn.makefile("rw")
    f.write(json.dumps(me(rank)) + "\n")
    f.flush()
    reply = json.loads(f.readline())
    conn.close()

    rank = reply["rank"]
    print("peers: rank=%d joined head=%s" % (rank, head_host), flush=True)
    return rank, 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--role", choices=["env", "join"], default="env")
    ap.add_argument("--port", type=int, default=29600)
    ap.add_argument("--timeout", type=int, default=60)
    ap.add_argument("--fail", type=int, default=-1)
    ap.add_argument("--hang", type=int, default=-1)
    ap.add_argument("--sleep", type=int, default=0)
    args = ap.parse_args()

    head_host = os.environ.get("LL_HEAD_HOST")
    if head_host is None:
        sys.exit("peers: LL_HEAD_HOST not set")
    nhosts = env_int("LL_NHOSTS")

    if args.role == "env":
        rank = env_int("LL_HOST_RANK")
        is_head = rank == 0
    else:
        rank = None
        is_head = short(socket.gethostname()) == short(head_host)

    if is_head:
        rank, rc = head(args, nhosts)
    else:
        rank, rc = worker(args, rank, head_host)

    if rc != 0:
        return rc

    if rank == args.fail:
        print("peers: rank=%d --fail, exit 1" % rank, flush=True)
        return 1

    if rank == args.hang:
        print("peers: rank=%d --hang" % rank, flush=True)
        while True:
            time.sleep(3600)

    if args.sleep > 0:
        time.sleep(args.sleep)

    return 0


if __name__ == "__main__":
    sys.exit(main())
