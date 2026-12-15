# LavaLite Administrator Guide — cgroups

## Overview

A LavaLite job is a cgroup with an allocation of resources: `mbd`
decides where it runs and what it gets, `sbd` on each execution host
creates its cgroup, starts the job script in it, controls it, reports
its usage and removes it. This page is what `sbd` does with cgroup v2,
file by file, and how to look at it on a host. The job model itself
is in [The Job](00-overview.md#the-job).

## The Job Is Its Cgroup

- One cgroup per job on each host it runs on. A job started on its
  first host only, the default, has one, on that host; a job with
  `--every-host` has one on every host, see
  [Every Host](02-queue-hosts-jobs.md#every-host).
- The job script is the first process in it. Everything the script
  starts stays in it, also a process that left the process group
  with `setsid`.
- The job lives until the cgroup is empty: the last process in it
  exits, not the script. Its exit status is the script's.
- At the end `sbd` reads the usage from the cgroup, reports it to
  `mbd`, and removes the cgroup once `mbd` acknowledged the finish.

## The Tree

```text
/sys/fs/cgroup/lavalite-<version>/      LL_CGROUP_ROOT
    cgroup.subtree_control              +memory +cpu +cpuset
    <host>/                             one sbd
        cgroup.subtree_control          +memory +cpu +cpuset
        cpuset.cpus.effective           the cpus sbd can pin to
        job_<jobid>/                    one job on this host
```

The tree follows the state directory, `var/state/sbd/<host>`: every
`sbd` owns a subtree named after its host, the sim name for a sim.
Two installed versions on one host, or several sims on one box, never
share a `job_<jobid>`, though each numbers its jobs from 1. See
[Directory Layout](00-overview.md#directory-layout).

`sbd` creates both levels at startup and writes `+memory +cpu` in
`cgroup.subtree_control` of each: a level that does not hand the
controllers down leaves the job cgroups without them. Then it writes
`+cpuset`, separately: without it there is no pinning, the rest works
the same. A fixed path is
used, not the cgroup `sbd` itself was started in, so `sbd` works the
same from systemd and from a terminal.

`LL_CGROUP_ROOT` in `ll.conf` replaces the root, the host is always
added, see `ll.conf(5)`.

## What sbd Writes and Reads

| File | When | What for |
|---|---|---|
| `memory.max` | job created, if it asked memory | the limit, `--mem` in bytes |
| `cpu.max` | job created, if it asked cpus | the quota, `<ncpus * 100000> 100000` |
| `cpuset.cpus` | job created, when pinning | the job's own cpus, e.g. `2,6` |
| `cpuset.cpus` | `sbd` start | the cpus of the running jobs, taken back |
| `cgroup.procs` | right after fork | the parent and the child both write the job pid, whichever runs first |
| `cgroup.events` | every check | `populated`: 1 the job is alive, 0 it can finish |
| `cgroup.freeze` | `SIGSTOP`, `SIGCONT` | 1 freezes every process, 0 thaws |
| `cgroup.kill` | `SIGKILL` | the kernel kills every process, also those forking meanwhile |
| `cgroup.procs` | any other signal | `kill()` to each pid listed |
| `memory.peak`, `memory.swap.peak`, `cpu.stat` | job ended | the usage reported to `mbd`, `bhist -l` shows it |

Notes:

- `cpu.max` is a quota: the job gets `ncpus` CPUs worth of time per
  100 ms period. Where the job is pinned, it is also bound to its own
  cpus, see [CPU Pinning](#cpu-pinning). It is written either way.
- A job over its `memory.max` is handled by the kernel: the OOM
  killer kills a process inside the job cgroup, nothing outside it.
  Swap is not limited: `sbd` writes no `memory.swap.max`.
- A signal other than `SIGSTOP`, `SIGCONT` and `SIGKILL` goes to the
  pids `sbd` read from `cgroup.procs`. A process forked right after
  the read misses it. `SIGKILL`, through `cgroup.kill`, has no such
  gap.
- On kernels without `memory.peak` and `memory.swap.peak` (before
  5.19, Rocky and Alma 9) the current value at the end of the job is
  reported instead.

## CPU Pinning

A job gets cpus of its own: `sbd` writes them in `cpuset.cpus` of the
job cgroup before the job starts, and the kernel keeps every process
of the job, forks included, on them.

- **`sbd` picks the cpus, `mbd` only counts them.** At startup `sbd`
  reads the cpus it can use from `cpuset.cpus.effective` of its
  subtree. A new job gets the first free ones.
- **Sibling threads together.** With hyperthreading, the cpus are
  handed out core by core, both threads of a core before the next
  core: a 2 cpu job gets one whole core, not one thread of two cores
  each shared with another job. Whether to use hyperthreading is the
  site's choice: turn it off in the BIOS or with
  `echo off > /sys/devices/system/cpu/smt/control` and `sbd` sees
  fewer cpus.
- **Only when NCPU fits.** At every register `sbd` asks `mbd` the
  `CPU` of its host in `llb.hosts`, as `bhosts` does. When it is not
  above the cpus `sbd` can use, new jobs are pinned. When it is, the
  host is oversubscribed on purpose and its jobs run unpinned, with
  `cpu.max` only: the kernel balances them over all the cpus. `sbd`
  logs which, the host works either way:

  ```text
  cpu pinning on: NCPU=8 cpus=8
  cpu pinning off: NCPU=32 above the 8 cpus of this host
  ```

- **Running jobs keep their cpus.** A change of `CPU` in `llb.hosts`
  reaches `sbd` with the `mbd` restart that reads it, and applies to
  new jobs.
- **Restart.** `sbd` takes the cpus of its running jobs back from
  their `cpuset.cpus`, nothing else is saved:
  `job=<jobid> cpuset restored cpus=2`.
- **Not enough free cpus**, `mbd` and `sbd` disagree on what runs on
  the host: the job runs unpinned and `sbd` logs
  `job=<jobid> not pinned: ncpus=4 free=2`.
- **Exclusive between jobs only.** The kernel does not reserve the
  cpus: anything outside the job can still run on them. System
  services and login sessions can be kept on a few cpus with systemd,
  for example `AllowedCPUs=0-1` on `system.slice` and `user.slice`.
  The jobs are not under those slices: the LavaLite root sits at the
  top of the tree.
- **Sims pin too.** Several sims on one box each pin to all the cpus
  of the box, their jobs can share cpus.

## What the Cgroup Does Not Do

The allocation is wider than what the cgroup enforces. `mbd` counts
storage, GPUs and tokens so that jobs do not overlap, but nothing on
the host stops a job from using more:

- Storage: bookkeeping only.
- GPUs: the job gets `CUDA_VISIBLE_DEVICES` with the ids `mbd`
  assigned on that host. CUDA honours it, but it is advisory: a job
  can still open any `/dev/nvidia*`. cgroup v2 has no device file to
  write; a device filter needs an eBPF program attached to the job
  cgroup, not done.
- Tokens: cluster wide, not on any host.
- GPU memory and utilisation are not in the cgroup, `memory.peak` is
  host memory only.

## Without a Cgroup

If `sbd` cannot create the job cgroup or put the job in it, the job
still runs. `sbd` logs the error and controls the job through its
process group: `killpg()` for every signal. This is a robustness
fallback, not a mode of operation: no limits, no usage, and a process
that left the process group is not reached.

If `cgroup_init` fails at `sbd` startup, every job on that host runs
this way: the `sbd` log has `cgroup init failed, resource enforcement
disabled`.

## Lost Cgroups

At startup, after loading its job state, `sbd` compares the
`job_<jobid>` cgroups under its subtree with the jobs it has a record
of. A cgroup with no record is a job `sbd` lost, for example killed
between starting the job and recording it. `sbd` logs it with its
processes and leaves it as it is:

```text
job=42 cgroup /sys/fs/cgroup/lavalite-2.0.1/node01/job_42 has no job record, populated=1, left as is
job=42 lost cgroup pid=12345
cgroup scan base=/sys/fs/cgroup/lavalite-2.0.1/node01 lost=1
```

`populated=1`: processes still run in it. `populated=0`: it is empty.
Nothing is killed or removed: the administrator decides. `mbd` may
have dispatched the job again meanwhile; check `bjobs` and `bhist`
first. See [Restarting an Execution
Host](03-operations.md#restarting-an-execution-host).

## Requirements

- cgroup v2, the unified hierarchy, mounted on `/sys/fs/cgroup`, see
  [the installation guide](01-install.md).
- The `memory` and `cpu` controllers enabled at the top:
  `cat /sys/fs/cgroup/cgroup.subtree_control` lists them. `cpuset`
  too, for [CPU Pinning](#cpu-pinning).
- `sbd` runs as root.

## Looking at a Job

On the execution host, as root:

```sh
CG=/sys/fs/cgroup/lavalite-2.0.1/$(hostname)
ls $CG
cat $CG/job_<jobid>/cgroup.procs     # its processes
cat $CG/job_<jobid>/cgroup.events    # populated, frozen
cat $CG/job_<jobid>/memory.max $CG/job_<jobid>/cpu.max
cat $CG/job_<jobid>/cpuset.cpus      # its cpus, empty when not pinned
cat $CG/job_<jobid>/memory.events    # oom, oom_kill
```

`ps -o pid,cgroup,args -p <pid>` shows the cgroup of any process,
`ps -o pid,psr,args -p <pid>` the cpu it runs on.

## Troubleshooting

- **`cgroup init failed`** in the `sbd` log: check cgroup v2 is
  mounted, the controllers are enabled at the top, and the root is
  writable. Jobs on that host run without cgroups until `sbd`
  restarts with it fixed.
- **A job stays `RUN` after its script ended**: something it started
  still runs, `cgroup.procs` shows what. This is the lifetime rule,
  not a hang: `bkill` the job, or `bkill -s 9`.
- **Jobs of an older version** stay in that version's tree, or in the
  flat `job_<jobid>` layout of releases before the host level. A new
  `sbd` does not see them. Drain the host before an upgrade, or kill
  those jobs and `rmdir` the old cgroups.
- **`cgroup no cpuset`** in the `sbd` log: the `cpuset` controller
  is not enabled above the LavaLite root. Jobs run unpinned.
- **An empty `job_<jobid>` left behind**, logged by the startup scan
  with `populated=0`: `rmdir` it.

## See Also

- [The Job](00-overview.md#the-job), the job model.
- [Every Host](02-queue-hosts-jobs.md#every-host), one cgroup per
  host.
- [Job Lifetime Tests](../testing/22-job-lifetime.md),
  [Job on Every Host Tests](../testing/23-every-host.md) and
  [CPU Pinning Tests](../testing/24-cpu-pinning.md).
- [Testing](06-testing.md), `hog` for limits and usage.
- `ll.conf(5)` for `LL_CGROUP_ROOT`.
