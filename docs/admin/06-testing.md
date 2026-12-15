# LavaLite Administrator Guide — Testing

## Overview

This chapter covers how LavaLite is tested: the layers, what each
one proves, and where the tests are. Testing is part of development,
not a step before a release. A feature goes in together with its
documentation and its tests. For example, `--every-host` came with
[Job on Every Host Tests](../testing/23-every-host.md), new `simqa`
scenarios and the `peers.py` reference app.

No special environment is needed. Most of the tests run on one box:
one machine with a few simulated hosts is a cluster for testing
purposes.

## Principles

- **Test the documented behaviour.** Each test checks something the
  administrator guide or a man page says, as the user who would do
  it, and checks it with the commands an administrator would use:
  `bjobs`, `bhist`, the daemon logs, the cgroup files.
- **Only the end state counts.** Under faults, intermediate failures
  are expected: a `bsub` refused while `mbd` restarts, a host
  `UNKNOWN` for a while. A test passes when every job is accounted
  for, its history is consistent, and no daemon crashed or tripped
  an assertion.
- **Plant the fault, don't wait for it.** Faults are made on purpose:
  freeze `sbd`, kill it, remove its state file, make it fail to create
  a job directory, stop it under `gdb` at the right line. A rare race
  becomes a repeatable test.
- **Reproduce before fixing.** A failure is reproduced first. The
  reproduction becomes a test, so the fix stays fixed.
- **One problem at a time.** Other problems found along the way
  become issues on Codeberg, not side fixes.
- **The daemons check themselves.** With `LL_ASSERT_COUNTERS=1` in
  `ll.conf`, `mbd` recomputes its host and queue counters from the
  jobs and logs `bad counters` on any difference. Set it for chaos
  runs: `chaos` looks for new `bad counters` at the end. Leave it off
  for performance runs, it costs a lot at large job counts.

## The Layers

### Manual Test Plan

`docs/testing/`, see the [testing README](../testing/README.md).

There is one file per area: commands, robustness, configuration
changes, chaos, authentication, job lifetime, every host. Each test
is a numbered `TEST-NNN` with its commands, expected result and pass
criteria, run on a real cluster by the user it names. Tests that
can't be scripted, such as stopping a daemon at a given line in
`gdb`, are marked manual.
[Things to Know](../testing/90-things-to-know.md) lists the limits
and by-design behaviour: read it before you report a failure.

### System Scripts

`src/tests/system/`, run with `run_tests.sh`.

These are the scripted subset of the command tests: submission
options, arrays, dependencies, holds, run limits, GPUs, tokens,
services. They run as a normal user against a running cluster, and
each script prints `PASS`, `FAIL` or `SKIP`.

### simqa

`src/tests/sim/simqa.sh`, see [simqa](../testing/simqa.md).

`simqa.sh` is self-contained, and it is the reason most robustness
testing is automated. One command, as root, on any box with a build
tree:

- generates its own configuration, keys, queues and token pool in a
  scratch directory
- starts its own `mbd` and two simulated `sbd`s, on its own port and
  under its own cgroup root
- runs the scenarios, each one planting a fault and checking the end
  state, `bhist` and the logs
- prints one line per scenario and a summary, and tears everything
  down

It needs no running cluster, and it can run next to an installed one
without touching it. The scenarios cover robustness (a silent or
rejecting `sbd`, orphans, replay), configuration changes, job
lifetime, and jobs on every host (a failing copy, a rejecting or down
host, an `mbd` restart). `SIMQA_ONLY` runs a subset, and `SIMQA_KEEP`
keeps the logs and state for a failure. Scenarios that need cgroup v2
print `SKIP` on a host without it.

### Simulated Hosts

A simulated host is an `sbd` started with `-s <name>` on a real host.
It registers under its own name and keeps its own state directory and
cgroup subtree. Its jobs really run, on the real host. To `mbd` and
to the commands, it is a host. See
[Directory Layout](01-install.md#directory-layout) and
[cgroups](05-cgroups.md#the-tree).

Simulated hosts are how a test sets the size of its cluster: a few
for detailed tests where every log line is read, several for load and
chaos. For example, one VM with five simulated hosts is enough to run
the every host tests: a job with a copy on every host, a host
rejecting, a host going down. `simqa` itself uses two.

### Chaos

`src/tests/chaos/`, see [Chaos](../testing/20-chaos.md).

Ordinary users keep the cluster busy, each in a window of their own:

- `jload` submits plain, array and dependent jobs, kills some, and
  holds or suspends others.
- `sload` starts service instances, connects to their endpoints, and
  deletes or abandons some.

At the same time the administrator runs `chaos`. It picks at random
whether to kill `mbd` or one `sbd`, freeze an `sbd` long enough for
the pid timeout, or stop a daemon for a while. It submits nothing.
systemd brings the daemons back. Every action is logged with a
timestamp, so a failure in `jload` or `sload` can be matched to what
`chaos` did at that moment.

The run passes when:

- `jload` and `sload` account for every job and instance they
  started
- the `bhist` history of random jobs is consistent: times never go
  back, a fork follows a dispatch, and the status is the one of the
  last finish, even when a job's events are spread over several
  manifest archives
- `chaos` finds no core file, no `Assertion` in the `mbd` journal,
  and no new `bad counters`

### Performance

`src/tests/perf/`: `bperf` and `perf20.sh`.

`perf20.sh` repeats the method of [Performance](04-performance.md),
to compare a version with the previous one. A slowdown counts as a
failure.

### Test Programs and Reference Apps

These are known workloads, kept in the tree so every test uses the
same ones:

- `src/tests/cgroups/hog.c` allocates and touches memory and burns
  CPU, to check `memory.max`, `cpu.max`, the cpus a pinned job runs
  on and the usage reported at the end of a job.
- `src/tests/netns/` checks the network namespace of a service
  instance.
- `src/tests/services/echo_server.py` is the service the service
  tests start, see its [README](../../src/tests/services/README.md).
- `src/tests/multihost/` has `peers.py`, a copy on every host that
  finds its peers through `LL_HEAD_HOST`, `LL_HOST_RANK` and
  `LL_NHOSTS`, and `mpi_hello`, one MPI job started from its first
  host. See its [README](../../src/tests/multihost/README.md) and
  [Multi-Host Jobs](02-queue-hosts-jobs.md#multi-host-jobs).

## Not Covered Yet

- `bhist`, `bhosts`, `bqueues`, `bgroups` and `btokens` have no test
  file of their own. They are exercised by the other tests.
- Real GPUs: the GPU tests check bookkeeping and
  `CUDA_VISIBLE_DEVICES`, not a device. See
  [What the Cgroup Does Not Do](05-cgroups.md#what-the-cgroup-does-not-do).

## Where to Start

- A new cluster:
  [Environment Validation](../testing/00-environment.md), then
  `src/tests/system/run_tests.sh`.
- A change in the daemons: `simqa.sh`, see
  [simqa](../testing/simqa.md).
- Before you trust a build under load: [Chaos](../testing/20-chaos.md).
- Robustness by hand: [Robustness Tests](../testing/18-robustness.md),
  [Job Lifetime Tests](../testing/22-job-lifetime.md),
  [Job on Every Host Tests](../testing/23-every-host.md),
  [CPU Pinning Tests](../testing/24-cpu-pinning.md).
