# CPU Pinning Tests

## Purpose

Verify that a job is bound to cpus of its own on its host, see
[CPU Pinning](../admin/05-cgroups.md#cpu-pinning):

- `sbd` logs the cpus it can pin to at startup.
- Every job gets its own cpus in `cpuset.cpus` of its cgroup while
  there are free ones, two pinned jobs never share one.
- With hyperthreading, a job gets the sibling threads of a core
  together.
- After an `sbd` restart the running jobs keep their cpus and new
  jobs do not get them.
- With `CPU` above the cpus of the host, the jobs that do not find
  free cpus run unpinned and the host works as before.

## Prerequisites

- Environment validation completed.
- An execution host with cgroup v2 and the `cpuset` controller
  enabled at the top: `cat /sys/fs/cgroup/cgroup.subtree_control`
  lists `cpuset`. Its `sbd` log has no `cgroup init failed` and no
  `cgroup no cpuset`.
- At least 4 cpus on that host, `hostA` below, and its `CPU` in
  `llb.hosts` not above them. A VM: give it enough virtual cpus. A
  sim pins like a real host.
- Root on `hostA`, to read the cgroups and restart `sbd`; root on the
  `mbd` host to change `llb.hosts` and restart `mbd`.
- `hog` from `src/tests/cgroups/hog.c`, built and visible on `hostA`:
  `gcc -O2 -o hog hog.c`.

`$CG` below is `LL_CGROUP_ROOT/<host>`, see
[Job Lifetime Tests](22-job-lifetime.md).

## Automation

`src/tests/sim/simqa.sh` runs TEST-353 and TEST-355 on a sim as
`t_cpuset`, see [simqa](simqa.md). On a box with fewer than 4 cpus
the sim is oversubscribed and the scenario checks the unpinned job of
TEST-356 instead.

```sh
sudo SIMQA_ONLY=t_cpuset ./src/tests/sim/simqa.sh
```

## TEST-352: The cpus in the sbd log

### Commands

On `hostA`:

```sh
systemctl restart lavalite-sbd
grep "cgroup cpuset cpus" <sbd log>
nproc
```

### Expected Result

```text
cgroup cpuset cpus=8
```

### Pass Criteria

`cpus` is the number of cpus of the host, as `nproc` prints, unless a
site restricted the cpuset above the LavaLite root.

---

## TEST-353: Two jobs, cpus of their own

### Commands

```sh
bsub --machines hostA --cpus 2 hog 100 600
bsub --machines hostA --cpus 2 hog 100 600
```

On `hostA`, for both jobs:

```sh
cat $CG/job_<jobid>/cpuset.cpus
for p in $(cat $CG/job_<jobid>/cgroup.procs); do ps -o pid,psr,args -p $p; done
top    # press 1 for the cpus
```

### Expected Result

- Each `cpuset.cpus` lists 2 cpus, the two lists have no cpu in
  common.
- `psr` of every process of a job is one of its cpus.
- `top` shows two busy cpus, one of each job's: `hog` burns one
  cpu, always one of its job's.
- The `sbd` log has `job=<jobid> cgroup cpuset.cpus=` with the same
  list.

### Pass Criteria

Each job runs on its own 2 cpus only.

---

## TEST-354: Sibling threads together

Only on a host with hyperthreading on:
`cat /sys/devices/system/cpu/smt/active` prints `1`.

### Commands

```sh
bsub --machines hostA --cpus 2 sleep 600
```

On `hostA`:

```sh
cat $CG/job_<jobid>/cpuset.cpus
cat /sys/devices/system/cpu/cpu<first>/topology/thread_siblings_list
```

### Expected Result

The job's 2 cpus are the `thread_siblings_list` of its first cpu:
one whole core.

### Pass Criteria

The 2 cpus are the two threads of one core.

---

## TEST-355: sbd restart keeps the cpus

### Commands

```sh
bsub --machines hostA --cpus 2 sleep 900    # job A
bsub --machines hostA --cpus 2 sleep 900    # job B
```

On `hostA`, note both `cpuset.cpus`, then:

```sh
systemctl restart lavalite-sbd
grep "cpuset restored" <sbd log>
```

```sh
bkill <job A>
bsub --machines hostA --cpus 2 sleep 900    # job C
```

On `hostA`: `cat $CG/job_<job C>/cpuset.cpus`.

### Expected Result

- The log has `job=<jobid> cpuset restored cpus=2` for A and B.
- B keeps its cpus.
- C gets 2 cpus, none of them B's.

### Pass Criteria

No two running jobs share a cpu after the restart.

---

## TEST-356: Oversubscribed host, the overflow runs unpinned

### Commands

On the `mbd` host, set `CPU` of `hostA` in `llb.hosts` to twice its
cpus, `2 × m` with `m` its cpus, and restart `mbd`.

```sh
bsub --machines hostA --cpus <m> sleep 600    # job A
bsub --machines hostA --cpus <m> hog 100 60   # job B
```

On `hostA`:

```sh
cat $CG/job_<job A>/cpuset.cpus
cat $CG/job_<job B>/cpuset.cpus
cat $CG/job_<job B>/cpu.max
grep "job=<job B> not pinned" <sbd log>
```

Set `CPU` back and restart `mbd`.

### Expected Result

- A has all `m` cpus, B none: its `cpuset.cpus` is empty, `cpu.max`
  is `<m * 100000> 100000`.
- The log has `job=<job B> not pinned: ncpus=<m> free=0 of <m> cpus`.
- Both jobs run, B ends `DONE`, `bhosts` shows `hostA` `ok`.

### Pass Criteria

The host keeps running jobs while oversubscribed: what fits is
pinned, the rest runs unpinned.
