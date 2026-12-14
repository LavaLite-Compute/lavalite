# Job Lifetime Tests

## Purpose

Verify the job lifecycle rule:

- A job lives until the last process in its cgroup exits. The job
  script exiting does not end the job.
- `sbd` never kills job processes on its own. No cleanup kill when the
  script exits, no timeout introduced by this rule.
- The job exit status is the exit status of the job script, also when
  the job ends much later, unless a terminating signal is sent on
  request after the script exited: then it is that signal.
- Every signal, from `bkill` or from `--terminate`, reaches every
  process in the job cgroup, also one that left the process group
  with `setsid`, also after the script exited.
- At startup `sbd` logs every job cgroup it has no record of, with
  its pids, and leaves it as it is.

## Prerequisites

- Environment validation completed.
- At least one execution host with cgroup v2 (see
  [Things to Know](90-things-to-know.md) and
  [cgroups](../admin/05-cgroups.md)). Check the `sbd` log has no
  `cgroup init failed`.
- Root on the execution host, to look at the job cgroup and restart
  `sbd`.
- A directory visible on the execution host for the job scripts below,
  for example `$HOME/lt`.

The job cgroup is `LL_CGROUP_ROOT/<host>/job_<jobid>`, default
`/sys/fs/cgroup/lavalite-<version>/<host>/job_<jobid>`, `<host>` the
execution host, the sim name for a sim. Below, `$CG` is
`LL_CGROUP_ROOT/<host>`, for example
`CG=/sys/fs/cgroup/lavalite-2.0.1/$(hostname)`. Its `cgroup.events`
shows what `sbd` sees:

```sh
cat $CG/job_<jobid>/cgroup.events
cat $CG/job_<jobid>/cgroup.procs
```

`populated 1` the job is alive, `populated 0` it can finish.

`bhist` prints the raw wait status: exit code 3 is
`exit_status: 768`.

### Job scripts

```sh
mkdir -p $HOME/lt

cat > $HOME/lt/linger.sh <<'EOF'
#!/bin/sh
sleep 60 &
exit 3
EOF

cat > $HOME/lt/escape.sh <<'EOF'
#!/bin/sh
setsid sleep 3600 &
exit 0
EOF

cat > $HOME/lt/nousr2.sh <<'EOF'
#!/bin/sh
setsid sh -c 'trap "" USR2; sleep 3600' &
exit 0
EOF

chmod 755 $HOME/lt/*.sh
```

## Automation

`src/tests/sim/simqa.sh` runs these tests on one box, see
[simqa](simqa.md):
`t_linger` TEST-330, `t_setsid_signals` TEST-331..333,
`t_setsid_kill9` TEST-334, `t_terminate_setsid` TEST-335,
`t_linger_sbd_restart` TEST-336, `t_no_children` TEST-337.

TEST-338 and TEST-339 are manual.

```sh
sudo SIMQA_ONLY="t_linger t_setsid_signals t_setsid_kill9 \
    t_terminate_setsid t_linger_sbd_restart t_no_children" \
    ./src/tests/sim/simqa.sh
```

## TEST-330: Script exits, child keeps the job running

### Commands

```sh
bsub $HOME/lt/linger.sh
sleep 10
bjobs <jobid>
```

On the execution host:

```sh
cat $CG/job_<jobid>/cgroup.events
```

Wait about 60 seconds.

```sh
bjobs -a <jobid>
bhist <jobid>
```

### Expected Result

- After 10 seconds the script has exited, the job is still `RUN`,
  `cgroup.events` shows `populated 1`.
- When `sleep` exits the job goes to `EXIT`.
- `bhist` shows `exit_status: 768`, the script's `exit 3`.

### Pass Criteria

The job is `RUN` until `sleep` exits, then `EXIT` with the script exit
status. The end time is about 60 seconds after the start, not 0.

---

## TEST-331: setsid does not escape the job

### Commands

```sh
bsub $HOME/lt/escape.sh
sleep 10
bjobs <jobid>
```

On the execution host:

```sh
cat $CG/job_<jobid>/cgroup.procs
ps -o pid,pgid,sid,cmd -p <pid from cgroup.procs>
```

### Expected Result

- The job is `RUN`.
- `cgroup.procs` lists the `sleep`. Its pgid and sid are its own, not
  the job's: it left the process group and is still in the cgroup.

### Pass Criteria

The job stays `RUN` while the `sleep` that called `setsid` runs.

Leave the job running for TEST-332.

---

## TEST-332: Stop and resume reach the escaped process

### Commands

With the job of TEST-331:

```sh
bkill --signal stop <jobid>
sleep 3
bjobs <jobid>
```

On the execution host:

```sh
cat $CG/job_<jobid>/cgroup.events
ps -o pid,stat,cmd -p <sleep pid>
```

Then:

```sh
bkill --signal cont <jobid>
sleep 3
bjobs <jobid>
```

Look at `cgroup.events` and `ps` again.

### Expected Result

- After `stop`: `USUSP`, `frozen 1`, the `sleep` is frozen.
- After `cont`: `RUN`, `frozen 0`.

### Pass Criteria

The freeze reaches a process outside the job process group, after the
script exited.

---

## TEST-333: Other signals reach the escaped process

### Commands

With the job of TEST-331:

```sh
bkill --signal term <jobid>
sleep 5
bjobs -a <jobid>
bhist <jobid>
```

On the execution host:

```sh
pgrep -f 'sleep 3600'
```

### Expected Result

- The `sleep` is gone, the cgroup emptied, the job finished.
- The job is `EXIT`, `bhist` shows `exit_status: 15`: the script
  was already reaped with `exit 0`, the signal sent on request replaces
  its status.
- The `sbd` log shows `cgroup signal 15 sent` and
  `exit_status=0xf from signal`.

### Pass Criteria

SIGTERM goes through the cgroup, not `killpg`, reaches the `setsid`
process, and the job ends `EXIT`.

---

## TEST-334: bkill kill after the script exited

### Commands

```sh
bsub $HOME/lt/escape.sh
sleep 10
bkill --signal kill <jobid>
sleep 5
bjobs -a <jobid>
```

On the execution host:

```sh
pgrep -f 'sleep 3600'
ls $CG/ | grep job_<jobid>
```

### Expected Result

- The job is `EXIT` at once, `mbd` does not wait for `sbd` on kill.
- No `sleep 3600` left on the host.
- Once the `sbd` log shows `finish_acked and freed` for the job, its
  cgroup is removed.

### Pass Criteria

`cgroup.kill` reaches the escaped process and the cgroup is cleaned
up.

---

## TEST-335: --terminate after the script exited

### Commands

```sh
bsub --terminate $(date -d '+2 min' +%H:%M) $HOME/lt/nousr2.sh
```

Wait until the deadline plus about 70 seconds.

```sh
bjobs -a <jobid>
```

The `sbd` log on the execution host.

### Expected Result

- At the deadline: `terminate_time reached, sending SIGUSR2`. The
  process ignores it, the job stays `RUN`.
- About 60 seconds later: `grace expired, sending SIGKILL`.
- The job finishes.

### Pass Criteria

SIGKILL is sent once after the grace period, through the cgroup, and
reaches the escaped process although the script exited long before.

---

## TEST-336: sbd restart while the job lingers

### Commands

```sh
bsub $HOME/lt/linger.sh
```

After about 10 seconds, the script has exited, restart `sbd` on the
execution host. Then wait about 60 seconds.

```sh
bjobs -a <jobid>
bhist <jobid>
```

### Expected Result

- The job stays `RUN` across the restart until `sleep` exits.
- `bhist` shows `exit_status: 768`: the script status saved at reap
  survives the restart.
- The `sbd` log after the restart does not show `read exit file` nor
  `declare exited` for the job.

### Pass Criteria

Final state `EXIT` with the script's exit status, not the fallback.

---

## TEST-337: Script with no children, unchanged behaviour

### Commands

```sh
bsub /bin/true
bsub /bin/false
sleep 10
bjobs -a <jobid1> <jobid2>
```

### Expected Result

`DONE` and `EXIT` within a few seconds, as before.

### Pass Criteria

A job whose processes all end with the script finishes at once.

---

## TEST-338: Job with no job record, lost job cgroup (manual)

A job runs, `sbd` loses its record. Its cgroup is the evidence. The
real cause is `sbd` killed between fork and state write; removing the
state file gives the same picture without racing for it.

### Commands

```sh
bsub --machines <host> sleep 300
```

On the execution host, as root, once the job is `RUN`:

```sh
systemctl stop lavalite-sbd
rm $LL_STATE_DIR/sbd/<host>/state/<jobid>/state
```

`KillMode=process`: the job keeps running. Start `sbd` under `gdb`
to watch the scan:

```sh
LL_CONF_DIR=<conf dir> gdb --args <prefix>/sbin/sbd
(gdb) break cgroup_scan_lost
(gdb) run
(gdb) continue
```

Or simply `systemctl start lavalite-sbd`. Then:

```sh
cat $CG/job_<jobid>/cgroup.events
cat $CG/job_<jobid>/cgroup.procs
grep 'job=<jobid>' <sbd log>
grep 'cgroup scan' <sbd log>
```

### Expected Result

- The `sbd` log shows:
  - `job=<jobid> cgroup .../job_<jobid> has no job record,
    populated=1, left as is`
  - one `job=<jobid> lost cgroup pid=<pid>` line per process, the
    `sleep` among them
  - `cgroup scan base=... lost=1`
- The cgroup and its processes are still there, `populated 1`.
- `sbd` kills nothing and removes nothing.

### Pass Criteria

The lost job is in the `sbd` log with its pids and still running.

### Note

At registration `sbd` does not know the job and reports it missing,
`mbd` puts it back to `PEND` and dispatches it again. If it lands on
the same host, the new copy goes into the same `job_<jobid>` cgroup
as the lost one. This is the known window of issue #15, the test
makes it visible, it does not fix it.

---

## TEST-339: Empty job cgroup with no job record (manual)

A job cgroup with nothing in it and no job record, as left by `sbd`
killed after creating the cgroup, before the fork.

### Commands

On the execution host, as root:

```sh
systemctl stop lavalite-sbd
mkdir $CG/job_999999
systemctl start lavalite-sbd
grep 'job=999999' <sbd log>
```

Remove it afterwards:

```sh
rmdir $CG/job_999999
```

### Expected Result

- The `sbd` log shows `job=999999 cgroup .../job_999999 has no job
  record, populated=0, left as is` and no `lost cgroup pid` line.
- The empty cgroup is still there until removed by hand.

### Pass Criteria

The empty cgroup is logged and left.

## Completion Criteria

The job lifetime test set passes when:

- A job stays `RUN` until the last process in its cgroup exits.
- Its exit status is the script's, also across an `sbd` restart.
- `setsid` does not take a process out of the job.
- stop, cont, term, kill and `--terminate` reach every process of the
  job after the script exited.
- A job without leftover processes finishes as before.
- A job cgroup with no job record is logged at `sbd` startup and left.
