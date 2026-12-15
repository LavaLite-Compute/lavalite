/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 *
 * cgroup v2 support for sbd job resource enforcement.
 *
 * Hierarchy:
 *   /sys/fs/cgroup/lavalite-<version>/  <- LL_CGROUP_ROOT, shared by the
 *       cgroup.subtree_control            sbds of this host, "+memory +cpu"
 *                                         then "+cpuset"
 *     <host>/                       <- cg_base, this sbd, created at init
 *       cgroup.subtree_control        <- we write "+memory +cpu" here,
 *                                        then "+cpuset"
 *       cpuset.cpus.effective         <- we read the cpus we can pin to
 *       job_123/
 *           cgroup.procs              <- parent and child write the job
 *                                        pid after fork, we read it to
 *                                        signal every job process
 *           cgroup.events             <- we read "populated": the job is
 *                                        alive until its last process ends
 *           cgroup.freeze             <- SIGSTOP / SIGCONT
 *           cgroup.kill               <- SIGKILL
 *           memory.max                <- we write limit here (mem_mb > 0)
 *           cpu.max                   <- we write quota here (ncpus > 0)
 *           cpuset.cpus               <- we write the job cpus when
 *                                        pinning, we read them back
 *                                        at restart
 *       job_124/
 *           ...
 *
 * The root defaults to /sys/fs/cgroup/lavalite-<version> and can be
 * overridden via LL_CGROUP_ROOT in ll.conf, the host is always added,
 * see sbd_host_name(): the sim name in sim mode. A fixed path is used
 * instead of
 * /proc/self/cgroup so that sbd works correctly whether launched from
 * a terminal or via systemd -- terminal sessions place sbd inside a
 * transient leaf cgroup where sub-cgroup creation fails.
 *
 * mem_mb == 0  -> no memory.max written (unlimited)
 * ncpus  == 0  -> no cpu.max written   (unlimited)
 *
 * Pinning: the job gets its own cpus of this host in cpuset.cpus. sbd
 * picks them, mbd only counts them: cpu_job[] says which job holds
 * which cpu, cpu_order[] is the order we hand them out, the sibling
 * threads of a core together. We pin only when NCPU of this host, as
 * mbd has it, fits the cpus we can use: an oversubscribed host runs
 * its jobs unpinned, with cpu.max only. Sims pin too, sims on one box
 * share its cpus.
 */

#include <dirent.h>
#include <errno.h>
#include <sched.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/lib/ll.conf.h"
#include "base/lib/ll.syslog.h"
#include "batch/sbd/sbd.h"

/*
 * cg_base is set once by cgroup_init() to a fixed path that does not
 * depend on how sbd was launched. Works from terminal and systemd alike.
 *
 * cg_base: LL_CGROUP_ROOT/<host>, as the state dir is
 * LL_STATE_DIR/sbd/<host>, see sbd_host_name(). Every sbd owns its
 * subtree: sims on one box, versions on one host, never share a
 * job_<id>.
 *
 * Default LL_CGROUP_ROOT: /sys/fs/cgroup/lavalite-<version>
 */
#define CG_BASE_MAX LL_BUFSIZ_4K /* fits any realistic cgroup path */
#define CG_PATH_MAX LL_BUFSIZ_8K /* base + job suffix */

static char cg_base[CG_BASE_MAX];

/* pinning, see the top of the file */
static int cg_cpuset;                 /* +cpuset enabled at both levels */
static int cpu_n;                     /* cpus we can pin to */
static int cpu_order[CPU_SETSIZE];    /* cpu_n cpus, the order to use */
static int64_t cpu_job[CPU_SETSIZE];  /* by cpu number, 0 free */
static int cpu_pin;                   /* NCPU fits: pin new jobs */
static int cpu_ncpus = -1;            /* NCPU of this host, -1 unknown */

/*
 * Write a NUL-terminated string to a cgroup control file.
 */
static int cg_write(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        LL_ERR("cgroup open(%s) failed: %m", path);
        return -errno;
    }

    size_t len = strlen(val);
    ssize_t n = write(fd, val, len);
    int err = errno;
    close(fd);

    if (n < 0) {
        LL_ERR("cgroup write(%s, %s) failed: %s", path, val, strerror(err));
        return -err;
    }

    return 0;
}

/*
 * Read a single integer from a cgroup file.
 * Returns 0 on success, -1 on error.
 */
static int cg_read_u64(const char *path, uint64_t *out)
{
    char buf[LL_BUFSIZ_32];
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    *out = (uint64_t) strtoull(buf, NULL, 10);
    return 0;
}

/*
 * Parse usage_usec from cpu.stat.
 * Format is key/value lines: "usage_usec 123456"
 */
static int cg_read_cpu_usec(const char *path, uint64_t *usec)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return -1;
    char line[LL_BUFSIZ_64];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "usage_usec ", 11) != 0)
            continue;
        *usec = (uint64_t) strtoull(line + 11, NULL, 10);
        found = 1;
        break;
    }
    fclose(f);
    if (found)
        return 0;
    return -1;
}

/*
 * Read a cpu list file, "0-3,8,10-11", into set. 0 ok, -1 failed.
 * An empty file is an empty set.
 */
static int cg_read_cpulist(const char *path, cpu_set_t *set)
{
    CPU_ZERO(set);

    FILE *f = fopen(path, "r");
    if (f == NULL)
        return -1;

    char buf[LL_BUFSIZ_4K];
    if (fgets(buf, sizeof(buf), f) == NULL) {
        fclose(f);
        return 0;
    }
    fclose(f);

    char *p = buf;
    while (*p != 0 && *p != '\n') {
        char *end;
        int a = (int) strtol(p, &end, 10);
        if (end == p)
            return -1;
        int b = a;
        p = end;
        if (*p == '-') {
            b = (int) strtol(p + 1, &end, 10);
            if (end == p + 1)
                return -1;
            p = end;
        }
        if (a < 0 || b < a || b >= CPU_SETSIZE)
            return -1;
        for (int c = a; c <= b; c++)
            CPU_SET(c, set);
        if (*p == ',')
            p++;
    }

    return 0;
}

/*
 * cpu_order_build - the cpus of avail in the order we hand them out:
 * every cpu followed by its sibling threads, so a job gets whole
 * cores before it shares one. The kernel numbers the first thread of
 * every core first, in number order a 2 cpu job would get one thread
 * of two cores, each shared with another job.
 */
static void cpu_order_build(cpu_set_t *avail)
{
    cpu_set_t placed;
    CPU_ZERO(&placed);
    cpu_n = 0;

    for (int c = 0; c < CPU_SETSIZE; c++) {
        if (!CPU_ISSET(c, avail))
            continue;
        if (CPU_ISSET(c, &placed))
            continue;

        cpu_order[cpu_n] = c;
        cpu_n++;
        CPU_SET(c, &placed);

        char path[LL_BUFSIZ_256];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
                 c);
        cpu_set_t sib;
        if (cg_read_cpulist(path, &sib) < 0)
            continue;

        for (int s = c + 1; s < CPU_SETSIZE; s++) {
            if (!CPU_ISSET(s, &sib))
                continue;
            if (!CPU_ISSET(s, avail))
                continue;
            if (CPU_ISSET(s, &placed))
                continue;
            cpu_order[cpu_n] = s;
            cpu_n++;
            CPU_SET(s, &placed);
        }
    }
}

/*
 * cpuset_init - enable cpuset below the root and read the cpus this
 * sbd can pin to. A failure only turns pinning off: memory and cpu
 * are already enabled, jobs run as before.
 */
static void cpuset_init(const char *root)
{
    char knob[CG_PATH_MAX];

    snprintf(knob, sizeof(knob), "%s/cgroup.subtree_control", root);
    if (cg_write(knob, "+cpuset") < 0) {
        LL_ERRX("cgroup no cpuset in %s, no cpu pinning", root);
        return;
    }

    snprintf(knob, sizeof(knob), "%s/cgroup.subtree_control", cg_base);
    if (cg_write(knob, "+cpuset") < 0) {
        LL_ERRX("cgroup no cpuset in %s, no cpu pinning", cg_base);
        return;
    }

    cpu_set_t avail;
    snprintf(knob, sizeof(knob), "%s/cpuset.cpus.effective", cg_base);
    if (cg_read_cpulist(knob, &avail) < 0) {
        LL_ERR("cgroup cannot read %s, no cpu pinning", knob);
        return;
    }

    cpu_order_build(&avail);
    if (cpu_n == 0) {
        LL_ERRX("cgroup %s is empty, no cpu pinning", knob);
        return;
    }

    cg_cpuset = 1;
    LL_INFO("cgroup cpuset cpus=%d", cpu_n);
}

/* create a cgroup if it does not exist and enable memory and cpu for
 * its children */
static int cg_mkdir_enable(const char *dir)
{
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        LL_ERR("cgroup mkdir(%s) failed: %m", dir);
        return -1;
    }

    char knob[CG_PATH_MAX];
    snprintf(knob, sizeof(knob), "%s/cgroup.subtree_control", dir);

    if (cg_write(knob, "+memory +cpu") < 0) {
        LL_ERR("cgroup enable controllers failed path=%s", dir);
        return -1;
    }

    return 0;
}

int cgroup_init(void)
{
    /*
     * Use a fixed path independent of how sbd was launched.
     * Running from a terminal puts sbd inside a transient gnome scope
     * cgroup which is a leaf -- creating children there fails with
     * ENOENT because the no-internal-process rule prevents sub-cgroups
     * under a cgroup that already contains processes.
     *
     * A fixed top-level path sidesteps this entirely.
     */
    const char *root = ll_params[LL_CGROUP_ROOT].val;

    char host[MAXHOSTNAMELEN];
    if (sbd_host_name(host, sizeof(host)) < 0)
        return -1;

    int n = snprintf(cg_base, sizeof(cg_base), "%s/%s", root, host);
    if (n <= 0 || n >= (int) sizeof(cg_base)) {
        LL_ERR("cgroup: LL_CGROUP_ROOT path too long");
        return -1;
    }

    /* the root, shared by the sbds on this host, then our own subtree.
     * Each level hands memory and cpu down to its children, or the
     * job_<id> cgroups get no controllers */
    if (cg_mkdir_enable(root) < 0)
        return -1;

    if (cg_mkdir_enable(cg_base) < 0)
        return -1;

    cpuset_init(root);

    LL_INFO("cgroup init ok base=%s", cg_base);
    return 0;
}

/*
 * cgroup_cpuset_host - NCPU of this host from mbd, at every register.
 * Pin new jobs when it fits the cpus we have. Running jobs keep their
 * cpus either way.
 */
void cgroup_cpuset_host(int ncpus)
{
    if (ncpus == cpu_ncpus)
        return;
    cpu_ncpus = ncpus;

    if (!cg_cpuset) {
        LL_INFO("cpu pinning off: no cpuset, NCPU=%d", ncpus);
        cpu_pin = 0;
        return;
    }

    if (ncpus > cpu_n) {
        LL_INFO("cpu pinning off: NCPU=%d above the %d cpus of this host",
                ncpus, cpu_n);
        cpu_pin = 0;
        return;
    }

    LL_INFO("cpu pinning on: NCPU=%d cpus=%d", ncpus, cpu_n);
    cpu_pin = 1;
}

/*
 * cpuset_job_pin - the first job->ncpus free cpus in cpu_order, written
 * in the job cgroup cpuset.cpus before the job starts. Not enough free
 * cpus, mbd and sbd disagree on what runs here: log it, the job runs
 * unpinned.
 */
static void cpuset_job_pin(struct sbd_job *job)
{
    if (!cpu_pin)
        return;
    if (job->ncpus <= 0)
        return;

    int pick[CPU_SETSIZE];
    int n = 0;
    for (int i = 0; i < cpu_n && n < job->ncpus; i++) {
        int c = cpu_order[i];
        if (cpu_job[c] != 0)
            continue;
        pick[n] = c;
        n++;
    }

    if (n < job->ncpus) {
        LL_ERRX("job=%ld not pinned: ncpus=%d free=%d", job->job_id,
                job->ncpus, n);
        return;
    }

    /* "c,c,c": at most 5 bytes a cpu below CPU_SETSIZE */
    char val[CPU_SETSIZE * 5];
    int len = 0;
    for (int i = 0; i < n; i++) {
        if (i > 0) {
            val[len] = ',';
            len++;
        }
        len += snprintf(val + len, sizeof(val) - len, "%d", pick[i]);
    }

    char knob[CG_PATH_MAX];
    snprintf(knob, sizeof(knob), "%s/job_%ld/cpuset.cpus", cg_base,
             job->job_id);
    if (cg_write(knob, val) < 0) {
        LL_ERR("job=%ld cgroup set cpuset.cpus=%s failed, not pinned",
               job->job_id, val);
        return;
    }

    for (int i = 0; i < n; i++)
        cpu_job[pick[i]] = job->job_id;

    LL_INFO("job=%ld cgroup cpuset.cpus=%s", job->job_id, val);
}

/* the job is gone from sbd, so are its cpus */
static void cpuset_job_free(struct sbd_job *job)
{
    for (int c = 0; c < CPU_SETSIZE; c++) {
        if (cpu_job[c] == job->job_id)
            cpu_job[c] = 0;
    }
}

/*
 * cgroup_cpuset_restore - at startup, after the job state is loaded:
 * the cpus of every job are in its cgroup, take them back. The cgroup
 * is the witness, nothing else is saved.
 */
void cgroup_cpuset_restore(void)
{
    if (!cg_cpuset)
        return;

    struct ll_list_entry *e;
    for (e = sbd_job_list.head; e; e = e->next) {
        struct sbd_job *job = (struct sbd_job *) e;

        char knob[CG_PATH_MAX];
        snprintf(knob, sizeof(knob), "%s/job_%ld/cpuset.cpus", cg_base,
                 job->job_id);

        cpu_set_t set;
        if (cg_read_cpulist(knob, &set) < 0)
            continue;

        int n = 0;
        for (int c = 0; c < CPU_SETSIZE; c++) {
            if (!CPU_ISSET(c, &set))
                continue;
            if (cpu_job[c] != 0)
                LL_ERRX("job=%ld cpu %d also held by job=%ld", job->job_id,
                        c, cpu_job[c]);
            cpu_job[c] = job->job_id;
            n++;
        }
        if (n > 0)
            LL_INFO("job=%ld cpuset restored cpus=%d", job->job_id, n);
    }
}

int cgroup_job_create(struct sbd_job *job)
{
    char path[CG_PATH_MAX];
    char knob[CG_PATH_MAX];
    char val[LL_BUFSIZ_32];

    snprintf(path, sizeof(path), "%s/job_%ld", cg_base, job->job_id);

    if (mkdir(path, 0755) < 0 && errno != EEXIST) {
        LL_ERR("job=%ld cgroup mkdir(%s) failed: %m", job->job_id, path);
        return -1;
    }

    if (job->mem_mb > 0) {
        snprintf(knob, sizeof(knob), "%s/job_%ld/memory.max", cg_base, job->job_id);
        snprintf(val, sizeof(val), "%lu", job->mem_mb * 1024 * 1024);

        if (cg_write(knob, val) < 0)
            LL_ERR("job=%ld cgroup set memory.max=%s failed", job->job_id, val);
        else
            LL_INFO("job=%ld cgroup memory.max=%s bytes", job->job_id, val);
    }

    if (job->ncpus > 0) {
        /*
         * cpu.max format: "quota period"
         * quota = ncpus * period -> ncpus CPUs worth of time per period.
         * period = 100000 us (kernel default).
         */
        snprintf(knob, sizeof(knob), "%s/job_%ld/cpu.max", cg_base, job->job_id);
        snprintf(val, sizeof(val), "%d 100000", job->ncpus * 100000);

        if (cg_write(knob, val) < 0)
            LL_ERR("job=%ld cgroup set cpu.max=%s failed", job->job_id, val);
        else
            LL_INFO("job=%ld cgroup cpu.max=%s", job->job_id, val);
    }

    cpuset_job_pin(job);

    return 0;
}

/*
 * cgroup_job_assign - put the job process into its cgroup. Called by
 * both sides of fork(), like setpgid(), whichever runs first wins and
 * the second write is a no-op:
 *  - the child, still root, before it execs job.sh: job.sh and all it
 *    forks start in the cgroup
 *  - the parent, before sbd handles another message: a signal for the
 *    job always finds it in the cgroup
 * cgroup.procs is not a data file, each write() asks the kernel to
 * move the pid, the kernel serializes them.
 */
int cgroup_job_assign(struct sbd_job *job, pid_t pid)
{
    char knob[CG_PATH_MAX];
    char val[LL_BUFSIZ_32];

    snprintf(knob, sizeof(knob), "%s/job_%ld/cgroup.procs", cg_base, job->job_id);
    snprintf(val, sizeof(val), "%d", (int) pid);

    if (cg_write(knob, val) < 0) {
        LL_ERR("job=%ld cgroup assign pid=%d failed", job->job_id, (int) pid);
        return -1;
    }

    LL_INFO("job=%ld cgroup assigned pid=%d", job->job_id, (int) pid);
    return 0;
}

/*
 * cgroup_job_populated - "populated" from the job cgroup.events, kept
 * by the kernel: 1 while a process of the job is in the cgroup, 0 once
 * the last one exited. The job.sh pid does not matter, job.sh can be
 * gone and its children still running.
 *
 *  1  processes in the cgroup
 *  0  cgroup empty: an answer, not an error. Also the job that could
 *     not be assigned, the caller asks its process group too
 * -1  cannot tell: no cgroup, open, read or parse failed
 *
 * Logged at debug only: on a host without cgroup this is every job
 * at every tick.
 */
static int cg_populated(int64_t job_id)
{
    char path[CG_PATH_MAX];
    snprintf(path, sizeof(path), "%s/job_%ld/cgroup.events", cg_base,
             job_id);

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        LL_DEBUG("job=%ld cgroup fopen(%s) failed: %m", job_id, path);
        return -1;
    }

    int populated = -1;
    char line[LL_BUFSIZ_64];
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "populated ", 10) != 0)
            continue;
        if (line[10] == '1')
            populated = 1;
        if (line[10] == '0')
            populated = 0;
        break;
    }
    fclose(fp);

    if (populated < 0)
        LL_DEBUG("job=%ld no populated in %s", job_id, path);

    return populated;
}

int cgroup_job_populated(struct sbd_job *job)
{
    int populated = cg_populated(job->job_id);
    return populated;
}

/*
 * cg_log_lost - a job cgroup sbd has no record of: one line for the
 * cgroup, one per pid in it. Nothing else is done, the cgroup and its
 * processes are left as they are.
 */
static void cg_log_lost(int64_t job_id)
{
    int populated = cg_populated(job_id);
    LL_ERRX("job=%ld cgroup %s/job_%ld has no job record, populated=%d, "
            "left as is",
            job_id, cg_base, job_id, populated);

    char path[CG_PATH_MAX];
    snprintf(path, sizeof(path), "%s/job_%ld/cgroup.procs", cg_base, job_id);

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        LL_ERR("job=%ld lost cgroup fopen(%s) failed: %m", job_id, path);
        return;
    }

    int pid;
    while (fscanf(fp, "%d", &pid) == 1)
        LL_ERRX("job=%ld lost cgroup pid=%d", job_id, pid);

    fclose(fp);
}

/*
 * cgroup_scan_lost - at startup, after the job state is loaded. The
 * job is its cgroup: a job_<id> cgroup with no job record is a job
 * sbd lost, for example sbd killed between fork and state write, or
 * between finish ack and cgroup removal. Log each one and leave it:
 * it is the evidence.
 */
void cgroup_scan_lost(void)
{
    DIR *dir = opendir(cg_base);
    if (dir == NULL) {
        LL_ERR("cgroup opendir(%s) failed: %m", cg_base);
        return;
    }

    int lost = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, "job_", 4) != 0)
            continue;

        char *end;
        int64_t job_id = strtoll(de->d_name + 4, &end, 10);
        if (*end != 0 || job_id <= 0)
            continue;

        struct sbd_job *job = sbd_job_lookup(job_id);
        if (job != NULL)
            continue;

        cg_log_lost(job_id);
        lost++;
    }
    closedir(dir);

    LL_INFO("cgroup scan base=%s lost=%d", cg_base, lost);
}

void cgroup_job_destroy(struct sbd_job *job)
{
    char path[CG_PATH_MAX];

    cpuset_job_free(job);

    snprintf(path, sizeof(path), "%s/job_%ld", cg_base, job->job_id);

    if (rmdir(path) < 0) {
        LL_ERR("job=%ld cgroup rmdir(%s) failed: %m", job->job_id, path);
        return;
    }

    LL_INFO("job=%ld cgroup destroyed", job->job_id);
}

int cgroup_job_freeze(struct sbd_job *job)
{
    char path[CG_PATH_MAX];

    snprintf(path, sizeof(path), "%s/job_%ld/cgroup.freeze", cg_base, job->job_id);

    if (cg_write(path, "1") < 0) {
        LL_ERR("job=%ld cgroup freeze failed", job->job_id);
        return -1;
    }

    LL_INFO("job=%ld cgroup frozen", job->job_id);
    return 0;
}

int cgroup_job_thaw(struct sbd_job *job)
{
    char path[CG_PATH_MAX];

    snprintf(path, sizeof(path), "%s/job_%ld/cgroup.freeze", cg_base, job->job_id);

    if (cg_write(path, "0") < 0) {
        LL_ERR("job=%ld cgroup thaw failed", job->job_id);
        return -1;
    }

    LL_INFO("job=%ld cgroup thawed", job->job_id);
    return 0;
}

int cgroup_job_kill(struct sbd_job *job)
{
    char path[CG_PATH_MAX];

    snprintf(path, sizeof(path), "%s/job_%ld/cgroup.kill", cg_base, job->job_id);

    if (cg_write(path, "1") < 0) {
        LL_ERR("job=%ld cgroup kill failed", job->job_id);
        return -1;
    }

    LL_INFO("job=%ld cgroup killed", job->job_id);
    return 0;
}

/*
 * cgroup_job_signal - signal every process in the job cgroup, also
 * those that left the job process group with setsid().
 *
 * SIGSTOP  -> cgroup.freeze 1
 * SIGCONT  -> cgroup.freeze 0
 * SIGKILL  -> cgroup.kill, the kernel kills all, forks included
 * others   -> kill() each pid in cgroup.procs. Not atomic: a process
 *             forked after the read misses the signal. Accepted.
 *
 * 0 ok, -1 failed, the caller falls back to the process group.
 */
int cgroup_job_signal(struct sbd_job *job, int sig)
{
    LL_DEBUG("enter job=%ld sig=%d", job->job_id, sig);
    if (sig == SIGSTOP)
        return cgroup_job_freeze(job);
    if (sig == SIGCONT)
        return cgroup_job_thaw(job);
    if (sig == SIGKILL)
        return cgroup_job_kill(job);

    char path[CG_PATH_MAX];
    snprintf(path, sizeof(path), "%s/job_%ld/cgroup.procs", cg_base,
             job->job_id);

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        LL_ERR("job=%ld cgroup fopen(%s) failed: %m", job->job_id, path);
        return -1;
    }

    int pid;
    while (fscanf(fp, "%d", &pid) == 1) {
        /* ESRCH: exited since the read */
        if (kill(pid, sig) < 0 && errno != ESRCH)
            LL_ERR("job=%ld kill(%d, %d) failed: %m", job->job_id, pid, sig);
    }
    fclose(fp);

    LL_INFO("job=%ld cgroup signal %d sent", job->job_id, sig);
    return 0;
}

int cgroup_job_collect(struct sbd_job *job)
{
    char path[CG_PATH_MAX];

    memset(&job->res_usage, 0, sizeof(job->res_usage));

    /*
     * Prefer peak usage if supported (kernel >= 5.19).
     * Fallback to current on older systems (Rocky/Alma 9).
     */
    uint64_t val = 0;
    snprintf(path, sizeof(path), "%s/job_%ld/memory.peak", cg_base, job->job_id);
    if (cg_read_u64(path, &val) < 0) {
        snprintf(path, sizeof(path), "%s/job_%ld/memory.current", cg_base,
                 job->job_id);
        cg_read_u64(path, &val);
    }
    job->res_usage.mem_mb = val / (1024 * 1024);

    val = 0;
    snprintf(path, sizeof(path), "%s/job_%ld/memory.swap.peak", cg_base,
             job->job_id);
    if (cg_read_u64(path, &val) < 0) {
        snprintf(path, sizeof(path), "%s/job_%ld/memory.swap.current", cg_base,
                 job->job_id);
        cg_read_u64(path, &val);
    }
    job->res_usage.swap_mb = val / (1024 * 1024);

    val = 0;
    snprintf(path, sizeof(path), "%s/job_%ld/cpu.stat", cg_base, job->job_id);
    if (cg_read_cpu_usec(path, &val) == 0)
        job->res_usage.cpu_time = (double) val / 1000000.0;

    return 0;
}
