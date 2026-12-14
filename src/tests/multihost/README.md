# Multi-host reference apps

Two small apps to keep handy for multi-host jobs, like `echo_server.py`
for services. Not built by `make`.

## peers.py: bsub --every-host

Python stdlib only. One copy runs on every host of the job, started by
that host's `sbd`, in the job cgroup of that host. The head listens on
a TCP port, the others connect and send rank, host, pid and cgroup.
The head prints the roster and checks the ranks are `0..N-1`.

Environment, set by `sbd` for every copy:

| variable | meaning |
|---|---|
| `LL_HEAD_HOST` | first host, where the head runs |
| `LL_HOST_RANK` | `0..N-1` |
| `LL_NHOSTS` | `N` |

Two ways to get a role:

- `--role env` (default): rank from `LL_HOST_RANK`, the head is rank 0.
  How torchrun gets it with `--node_rank`.
- `--role join`: the app's own protocol. The copy on `LL_HEAD_HOST`
  is the head and gives ranks in arrival order. How Ray and Dask work.
  Needs one copy per host: it cannot run on a single box.

Failure knobs, applied after the rendezvous:

- `--fail N`: rank N exits 1. The other ranks must be killed, the job
  goes `ENDING` then `EXIT`.
- `--hang N`: rank N never exits. The job stays `RUN` until `bkill`
  or its run limit.
- `--sleep S`: the ranks sleep S seconds before exiting, so a failing
  rank finds the others still running.

Other options: `--port` (default 29600), `--timeout` seconds to wait
for the rendezvous (default 60).

### Through LavaLite

```sh
bsub --nhosts 3 --every-host python3 /path/peers.py
bsub --nhosts 3 --every-host python3 /path/peers.py --role join
bsub --nhosts 3 --every-host python3 /path/peers.py --fail 2 --sleep 300
bsub --nhosts 3 --every-host python3 /path/peers.py --hang 1
```

Rank 0's stdout has the roster. Every `cgroup=` line must show
`/lavalite/job_<jobid>` on its own host.

### By hand, without LavaLite

On one box, env role:

```sh
for r in 0 1 2; do
    LL_HEAD_HOST=localhost LL_NHOSTS=3 LL_HOST_RANK=$r \
        python3 peers.py &
done
wait
```

## mpi_hello.c: self-launch baseline

Every rank prints rank, host, pid and cgroup. `mpi_hello.sh` turns
`LL_HOSTS`, `hostA:2,hostB:2`, into an Open MPI hostfile and runs `mpirun` over ssh. This
is the case LavaLite does not launch: ranks on the other hosts are
outside the job cgroup, and the output shows it.

```sh
mpicc -o mpi_hello mpi_hello.c
MPI_HELLO=$PWD/mpi_hello bsub --nhosts 2 --cpus 2 ./mpi_hello.sh
```

`MPI_HELLO` must be a path every host sees.
