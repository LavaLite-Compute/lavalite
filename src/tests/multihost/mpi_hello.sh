#!/bin/sh
# mpi_hello.sh - job script for the self-launch baseline.
#
#   bsub --nhosts 2 --cpus 2 ./mpi_hello.sh
#
# LL_HOSTS is "hostA:2,hostB:2". Turn it into an Open MPI hostfile
# and let mpirun start the ranks over ssh. The job runs a copy of this
# script, so MPI_HELLO names the binary, on a path every host sees.

MPI_HELLO=${MPI_HELLO:-$HOME/lavalite/src/tests/multihost/mpi_hello}

hostfile=$LL_JOBDIR/hostfile
echo "$LL_HOSTS" | tr ',' '\n' | awk -F: '{ print $1 " slots=" $2 }' > $hostfile

np=$(awk '{ split($2, s, "="); n += s[2] } END { print n }' $hostfile)

exec mpirun --hostfile $hostfile -np $np $MPI_HELLO
