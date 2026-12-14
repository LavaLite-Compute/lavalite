# Job on Every Host Tests

## Purpose

Verify `bsub --every-host`, see `bsub(1)` and the [admin guide](../admin/02-queue-hosts-jobs.md) section *Every Host*:

- The job script runs on every host of the job, one copy per host,
  each in the job cgroup of its host, with `LL_HEAD_HOST`,
  `LL_HOST_RANK`, `LL_NHOSTS`, `LL_NCPUS`.
- `--machines` keeps its order: the first host is the head and rank 0.
- All or nothing: `RUN` once every host forked, `DONE` when every copy
  exits 0. A copy exiting non-zero kills the others, `EXIT`. A host
  rejecting or losing the job kills the others, back to `PEND`.
- When the job was told to end, by bkill, its run limit or --terminate, a copy
  exiting non-zero does not kill the others: they all got the signal and each is
  shutting down its own way, for example in a TERM handler. The job ends when the
  last copy exits.
- The ranks survive an `mbd` restart and compaction. `bhist -l` shows
  each host's part.

## Prerequisites

- Environment validation completed.
- Two execution hosts, `hostA` and `hostB` below, in one queue. Real
  hosts or sims; sims on one box each have their own cgroup subtree.
- Root on both hosts, to look at processes and cgroups and to stop
  `sbd`; root on the `mbd` host to restart `mbd`.
- A directory every host sees, `$HOME/eh` below, for the scripts and
  their output.
- `python3` on both hosts for `peers.py`. `src/tests/multihost/` of
  the source tree in a directory every host sees, `$MH` below.

`bhist` prints the raw wait status: exit code 3 is `exit_status: 768`,
killed by SIGKILL `exit_status: 9`.

Every copy opens the same `--stdout` path. On a directory every host
sees, the copies write over each other: the tests send it to `/tmp`,
local to each host, and read the head host's.

### Job scripts

```sh
mkdir -p $HOME/eh

# every copy writes its environment, then sleeps $1
cat > $HOME/eh/env.sh <<'EOF'
#!/bin/sh
env | grep '^LL_\|^CUDA' | sort > $HOME/eh/$LL_JOBID.$LL_HOST_RANK
sleep ${1:-5}
EOF

# rank $1 exits 0 at once, the others sleep $2
cat > $HOME/eh/quick.sh <<'EOF'
#!/bin/sh
if [ "$LL_HOST_RANK" = "$1" ]; then
    exit 0
fi
sleep $2
EOF

# TERM handler: rank 0 needs 1 second to shut down, rank 1 needs 4
cat > $HOME/eh/trap.sh <<'EOF'
#!/bin/sh
trap 'sleep $((1 + LL_HOST_RANK * 3)); touch $HOME/eh/$LL_JOBID.trap.$LL_HOST_RANK; exit 3' TERM
sleep 600 &
wait
EOF

chmod 755 $HOME/eh/*.sh
```

---

## Tests

### TEST-340: Every host runs the script

#### Commands

```sh
bsub --nhosts 2 --every-host sleep 30
bjobs <jobid>
# on hostA and on hostB
pgrep -a sleep
cat $CG/job_<jobid>/cgroup.procs
# after 30 seconds
bjobs -a <jobid>
bhist -l <jobid>
```

`$CG` is `LL_CGROUP_ROOT/<host>` on each host, see
[Job Lifetime Tests](22-job-lifetime.md) and
[cgroups](../admin/05-cgroups.md#looking-at-a-job).

#### Expected Result

- `bjobs` shows `RUN` with both hosts.
- On each host one `sleep 30`, in that host's `job_<jobid>` cgroup.
- `DONE` after 30 seconds.
- `bhist -l`: `Forked  rank 0 on hostA`, `Forked  rank 1 on hostB`,
  a `Host done ... done` for each rank, then `Finished  state: DONE`.

#### Pass Criteria

One copy per host, each in its own cgroup, the job ends when both
ended.

### TEST-341: Environment and --machines order

#### Commands

```sh
bsub --machines hostB,hostA --every-host --cpus 2 $HOME/eh/env.sh
# after it is DONE
cat $HOME/eh/<jobid>.0 $HOME/eh/<jobid>.1
```

#### Expected Result

- Rank 0 ran on `hostB`: both files have `LL_HEAD_HOST=hostB`,
  `LL_HOSTS=hostB:2,hostA:2`, `LL_NHOSTS=2`, `LL_NCPUS=2`.
- `<jobid>.0` has `LL_HOST_RANK=0`, `<jobid>.1` has `LL_HOST_RANK=1`.

#### Pass Criteria

The ranks follow the order of `--machines`, every copy gets its rank
and the allocation.

### TEST-342: A host listed twice is refused

#### Commands

```sh
bsub --machines hostA,hostA --every-host sleep 1
```

If a host group contains `hostA`, also:

```sh
bsub --machines "<group> hostA" --every-host sleep 1
```

#### Expected Result

- The first: `bsub: --machines: host hostA listed twice`, exit 1.
- The second: refused by `mbd`, `Invalid argument`; the `mbd` log
  has `lists a host twice`.

#### Pass Criteria

No job is submitted with a host twice.

### TEST-343: Without --every-host, the first host only

#### Commands

```sh
bsub --nhosts 2 $HOME/eh/env.sh
# after it is DONE
ls $HOME/eh/<jobid>.*
bhist -l <jobid>
```

#### Expected Result

- Only `<jobid>.0` exists, with `LL_HOST_RANK=0` and both hosts in
  `LL_HOSTS`.
- `bhist -l` shows `Forked  rank 0` only.

#### Pass Criteria

A multi-host job without `--every-host` starts on its head only.

### TEST-344: peers.py, role from the environment

#### Commands

```sh
bsub --nhosts 2 --every-host -o /tmp/%J.out python3 $MH/peers.py
# on the head host, the first host of bjobs
cat /tmp/<jobid>.out
```

#### Expected Result

- `peers: rank=0 ...` and `peers: rank=1 ...`, each with its own
  host, and `cgroup=.../<host>/job_<jobid>` of that host.
- `peers: 2 hosts ok`, the job `DONE`.

#### Pass Criteria

The copies find each other through `LL_HEAD_HOST` and every copy is
in the job cgroup of its host.

### TEST-345: peers.py, role from its own protocol

#### Commands

```sh
bsub --nhosts 2 --every-host -o /tmp/%J.out \
    python3 $MH/peers.py --role join
# on the head host
cat /tmp/<jobid>.out
```

#### Expected Result

As TEST-344: the copy on `LL_HEAD_HOST` is the head and gives rank 1
to the other.

#### Pass Criteria

An app that ignores `LL_HOST_RANK` runs too.

### TEST-346: A copy fails, the others are killed

#### Commands

```sh
bsub --nhosts 2 --every-host python3 $MH/peers.py --fail 1 --sleep 300
bjobs <jobid>     # right after the failure
bhist -l <jobid>
```

#### Expected Result

- `bjobs` may show `ENDING` for a moment, then `EXIT`, well before
  300 seconds.
- `bhist -l`: `Host done  rank 1 ... exit exit_status: 256`,
  `Ending  rank 1 on <host> failed, the others killed`,
  `Host done  rank 0 ... exit exit_status: 9`,
  `Finished  state: EXIT exit_status: 256`.
- No `peers.py` left on either host.

#### Pass Criteria

The first failure ends the job on every host, the job's exit status
is the failed copy's.

### TEST-347: A graceful bkill is not turned into a kill -9

#### Commands

```sh
bsub --machines hostA,hostB --every-host $HOME/eh/trap.sh
sleep 3
bkill <jobid>
# after it is EXIT
ls $HOME/eh/<jobid>.trap.*
bhist -l <jobid>
```

#### Expected Result

- Both `<jobid>.trap.0` and `<jobid>.trap.1` exist: rank 1 finished
  its 4 second handler although rank 0 ended 3 seconds earlier.
- `bhist -l` has the `Signal` line, both `Host done ... exit`
  lines with `exit_status: 768`, no `Ending` line.
- The `mbd` log has `rank=0 exited, told to end, no kill`.

#### Pass Criteria

After `bkill` `mbd` adds no SIGKILL of its own.

### TEST-348: bkill -s 9 ends it at once

#### Commands

```sh
bsub --nhosts 2 --every-host sleep 600
bkill -s 9 <jobid>
bjobs -a <jobid>
# on both hosts
pgrep -a sleep
```

#### Expected Result

`EXIT` at once, no `sleep 600` left on either host.

#### Pass Criteria

`bkill -s 9` cleans every host.

### TEST-349: A rejecting host sends the job back to pending

#### Commands

On `hostB`, as root, make `sbd` fail to create the job directory, as
in [TEST-235](18-robustness.md#test-235-rejecting-sbd-taints-its-host):

```sh
jd=$LL_STATE_DIR/sbd/hostB/jobs
mv $jd $jd.save && touch $jd
```

```sh
bsub --machines hostA,hostB --every-host sleep 600
bjobs <jobid>
bhosts
bhist -l <jobid>
```

Then restore `hostB`:

```sh
rm $jd && mv $jd.save $jd
```

#### Expected Result

- The `mbd` log: `rank=1 rejected by sbd=hostB`, `ending=pend`,
  `all 2 hosts done, back to pending`.
- No `sleep 600` left on `hostA`: its copy was killed.
- `bhosts` shows `hostB` `ok|tainted`, the job `PEND`.
- `bhist -l`: `Host done  rank 1 on hostB rejected`,
  `Ending  ... rejected or lost, the others killed, back to pending`.
- After the taint expires the job is dispatched again and runs.

#### Pass Criteria

One host refusing makes the whole job pending, nothing keeps running.

### TEST-350: sbd down during the job

#### Commands

```sh
bsub --machines hostA,hostB --every-host sleep 60
# on hostB, as root
systemctl stop lavalite-sbd
bjobs <jobid>
systemctl start lavalite-sbd
bjobs <jobid>
```

Then the same, but instead of starting `sbd` again:

```sh
bkill -s 9 <jobid>
bjobs -a <jobid>
# on hostB
systemctl start lavalite-sbd
pgrep -a sleep
```

#### Expected Result

- While `sbd` on `hostB` is down the job is `UNKNOWN`; the `sleep` on
  `hostB` keeps running.
- With `sbd` back the job is `RUN`, then `DONE`.
- With `bkill -s 9` the job is `EXIT` at once, the copy on `hostA`
  goes; the copy on `hostB` goes when its `sbd` registers again, its
  log has `not running in mbd, killing it`.

#### Pass Criteria

A down host makes the job `UNKNOWN`, not dead; `bkill -s 9` is the
way out.

### TEST-351: mbd restart and compaction keep the ranks

#### Commands

On the `mbd` host set `LL_MBD_JOB_FINISH_THRESHOLD=1` and
`LL_MBD_JOB_FINISH_PERIOD=0` so every restart compacts, finish any
other job first.

```sh
# rank 1 ends at once, rank 0 runs 60 seconds
bsub --machines hostA,hostB --every-host $HOME/eh/quick.sh 1 60
# wait until bhist shows rank 1 done
bhist -l <jobid>
# as root on the mbd host, twice
systemctl restart lavalite-mbd
bjobs <jobid>
bhist -l <jobid>
# after 60 seconds
bjobs -a <jobid>
```

#### Expected Result

- After each restart the job is still `RUN`; `sbd` on `hostB` does
  not report it missing, the `mbd` log has no `back to pending`.
- `bhist -l` still shows both `Forked` lines and rank 1 done.
- `DONE` after 60 seconds.

#### Pass Criteria

What each host did survives restart and compaction. Without the rank
records `hostB` reported the job missing and it was requeued.

---

## Completion Criteria

- Every host runs one copy, in its own cgroup, with its rank.
- `--machines` order is the rank order, a host twice is refused.
- A failure kills the rest, a reject or a lost host requeues the job.
- A told-to-end job is not killed by `mbd`.
- A down host is `UNKNOWN`, `bkill -s 9` ends the job.
- Ranks survive `mbd` restart and compaction, `bhist -l` shows them.

## Automation

`simqa.sh` runs most of these on its sims: `t_every_host_done`,
`t_every_host_fail`, `t_every_host_bkill`, `t_every_host_reject`,
`t_every_host_mbd_restart`, `t_every_host_sbd_down`,
`t_every_host_sbd_down_kill9`, `t_every_host_bkill_trap`,
`t_machines_order`, see [simqa](simqa.md). `peers.py` and real
cgroups are manual.
