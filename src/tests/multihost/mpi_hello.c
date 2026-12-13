/*
 * mpi_hello.c - self-launch baseline for multi-host jobs.
 *
 * Every rank prints its rank, host and cgroup. Ranks started by
 * mpirun on hosts other than the first are outside the job cgroup:
 * LavaLite does not launch them.
 *
 * mpicc -o mpi_hello mpi_hello.c
 */
#include <mpi.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    MPI_Init(&argc, &argv);

    int rank;
    int size;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);

    char host[256];
    gethostname(host, sizeof(host));

    char cg[512];
    cg[0] = 0;
    FILE *fp = fopen("/proc/self/cgroup", "r");
    if (fp != NULL) {
        if (fgets(cg, sizeof(cg), fp) == NULL)
            cg[0] = 0;
        fclose(fp);
    }

    printf("mpi_hello: rank=%d size=%d host=%s pid=%d cgroup=%s", rank, size,
           host, (int) getpid(), cg);
    fflush(stdout);

    MPI_Finalize();
    return 0;
}
