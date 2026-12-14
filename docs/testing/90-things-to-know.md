# Things to Know

Behaviour that is by design, or known and not fixed yet. Read before
filing a test failure.

## Services

- **No local access to an endpoint.** The DNAT rule for `ext_port`
  lives in the `prerouting` chain, which only sees traffic arriving
  from another host. `curl host:ext_port` from the execution host
  itself gets nothing. Test from another host, or on the execution
  host use the netns address: `ip netns exec svc<N> ip addr`, then
  `curl 10.200.x.y:<PORT>`.

- **iproute2 and nft are required** on execution hosts. Without `ip`
  sbd logs only `namespace setup failed: No such file or directory`
  and rejects the dispatch.

- **Rejecting host.** A dispatch rejected by `sbd` goes back to
  pending and the host is tainted for 60 seconds, `ok|tainted` in
  `bhosts`. A broken host (missing `ip`, bad state dir) gets one job a
  minute, not one every tick. Look at the `sbd` log, not at the job.

- **Endpoint changes on restart.** The job ID is the stable handle.
  After a relocation look the endpoint up again with `bservices`.

- **Routing beyond the login node** is the site's business. Users
  reach compute endpoints through `ssh -L` from the login node.

- **COMMAND is run by the job shell as is.** Runtime, image and binds
  are the site's. The environment has `HOME`, `USER`, `LL_SVC_PORT`
  and, when `TOKEN_ENV` is set, `LL_SVC_TOKEN` plus the `TOKEN_ENV`
  name. Do not put the token on the command line: `ps` shows argv to
  every user. Prefer an app that reads it from the environment.

- **Apptainer passes the environment** into the container. Other
  runtimes may not, and may create their own netns or cgroup; such a
  runtime needs flags in `COMMAND` and is not tested.

- **Apptainer binds only `$HOME`, `/tmp` and the cwd.** A shared area
  like `/export` is invisible inside the container, and the job fails
  with `No such file or directory` although the file exists on the
  host. Two ways, both site configuration:
  - `bind path = /export` in `/etc/apptainer/apptainer.conf` on every
    execution host: all containers see it, LavaLite or not;
  - `--bind /export` in the service `COMMAND`: only that service.

- **An instance keeps the `COMMAND` it was started with.** A change in
  `llb.services` applies to new instances only; delete and start the
  existing ones again.

- **`QUEUE` is mandatory for a service.** A block with an error
  (missing `COMMAND`/`QUEUE`/`PORT`, unknown queue or key) is not
  configured; the `mbd` log says why, the other services load.

- **Removing a service with live instances** makes them `ORPHAN` in
  `bjobs`: frozen, still charged on their hosts, not listed by
  `bservices`. Their processes keep running. Only `bkill -s kill` ends
  an orphan. Restoring the block heals them, same endpoint and token
  (TEST-248). Delete the instances (`bservices -d`) before removing
  the service.

- **`RESTART` belongs to the instance.** It is fixed when the
  instance is created and kept across `mbd` restarts. Changing
  `RESTART` in `llb.services` affects new instances only; instances
  already pending or running keep the policy they were started with.

## Time limits

- **Two limits.** `--terminate` is an absolute time, enforced by
  `sbd`. `--time` / `RUNLIMIT` is a duration, enforced by `mbd`.

- **The run limit counts from the first start** and is never reset:
  not by a restart of the service, not by a requeue after an `sbd`
  failure. A batch job requeued by an infrastructure failure keeps
  counting too.

- **Precision is one scheduler tick** (`--sched-timer`, default 2s).
  Then one minute of grace between SIGTERM and SIGKILL.

- **Out of time while pending** means `EXIT` without dispatch. The
  check runs in the scheduler loop, which only runs when a host has
  free slots: on a full cluster the job stays `PEND` until a slot
  frees.

- **`bkill -s cont` on a held job** past its deadline releases it
  straight to `EXIT`.

## Display

- **`DISP` is not a state.** It is `RUN` without a pid: dispatched,
  not yet forked. `bjobs --run` includes it. `bhist` shows
  `Dispatched` without `Forked`.

- **`UNKNOWN`** is shown for `RUN`/`SUSP` jobs whose host `sbd` is
  disconnected, for example right after an `mbd` restart.

- **`bsub` without `--queue`** prints `is submitted to the default
  queue`: the queue name is not in the submit reply. `bjobs` shows it.

## Configuration

- **mbd stays up on errors in `llb.services` and `llb.queues`**: a
  dead `mbd` cannot say anything. A bad service is skipped. In a queue
  a bad value takes its default, an unknown key is ignored, an unknown
  host is skipped, and a queue without `HOSTS` or with no valid host
  is kept and schedules nothing: its jobs pend with their reason, see
  `llb.queues(5)`. A required `ll.conf` parameter that is missing
  (`LL_STATE_DIR`, `LL_MBD_PORT`, `LL_MBD_HOST`, `LL_MBD_USER`,
  `LL_DEFAULT_QUEUE`), a `LL_DEFAULT_QUEUE` that names no queue, a
  port in use, or a syntax error in `llb.hosts` still stops `mbd`: the
  reason is in the `mbd` log. After a restart check
  the line `hosts=N queues=N groups=N services=N services_skipped=N`
  in the `mbd` log.

- **`HOSTS = all`** in `llb.queues` means every host in `llb.hosts`.
  `all` is reserved: a host, sim or HostGroup named `all` stops `mbd`.
  A queue with no `HOSTS` line has no host; there is no implicit all.

- **Lowering capacity drains a host or a token pool.** Lowering
  `CPU`, `MEM`, `STORAGE`, the GPUs or a pool's `AVAILABLE` below what
  running jobs use is legal: the jobs keep running, `bhosts -l` shows
  used above total, `btokens` shows a negative `FREE`, and nothing new
  is dispatched until it fits again.

- **GPU ids are counted, not tracked per job.** After a GPU count is
  lowered under running jobs the free count is right only once the
  host has drained.

## Environment

- **sbd detects a dead link to mbd within about 90 seconds.** `sbd`
  sends nothing while idle; TCP keepalive on its socket to `mbd`
  (probes after 60s of silence, 3 every 10s) and a 90s
  `TCP_USER_TIMEOUT` for unacknowledged data close a dead connection,
  and `sbd` reconnects. A hung `mbd` whose kernel still answers is not
  detected this way.

- **A job stays RUN after its script exits.** By design: the job lives
  until the last process in its cgroup exits, and `sbd` never kills
  job processes on its own. A process the script left in the
  background keeps the job `RUN` and its resources held. The exit
  status is the script's, also when the job ends later. A terminating
  signal sent on request after the script exited, `bkill --signal term`
  or a run limit, replaces it: the job ends `EXIT` with that signal,
  even if the process caught it and exited by itself. Not a hang: look
  at `cgroup.procs` of the job cgroup.

- **If cgroup setup fails, job control falls back to the process
  group.** cgroup v2 is required (see
  [cgroups](../admin/05-cgroups.md#without-a-cgroup)).
  `sbd` sends every signal through the job cgroup when it has
  processes: SIGSTOP and SIGCONT freeze and thaw it, SIGKILL is
  `cgroup.kill`, other signals go to each process in `cgroup.procs`.
  That also reaches processes that left the job's process group. If
  `sbd` logs `cgroup init failed, resource enforcement disabled`,
  usually missing delegation, it keeps running degraded: memory and
  CPU are not enforced, signals go through `killpg` and job liveness
  is its process group. A process that called `setsid()` escapes both,
  and the job can finish with it still running. The same holds for a
  job that could not be assigned to its cgroup (`child not in its
  cgroup, process group only` in the `sbd` log). Fix the cgroup setup,
  this is not a supported configuration.

- **A failed kill is not reported to the user.** `bkill` and
  `bservices -d` return as soon as `mbd` queued the signal. If `sbd`
  fails it, only the `mbd` and `sbd` logs say so, and a deleted
  service instance stays `RUN` (no longer restartable).

- **Shared state is supported.** `LL_STATE_DIR` may be local or on a
  shared filesystem: `mbd` uses `state/mbd`, each `sbd` its own
  `state/sbd/<hostname>`, so hosts never share files. Daemons run with
  that directory as working directory: a core file lands there when
  `kernel.core_pattern` writes to the cwd.

- **`make install` resets permissions.** Run `post-install.sh` after
  every install, or `bhist` fails with `EACCES` on the manifest.
