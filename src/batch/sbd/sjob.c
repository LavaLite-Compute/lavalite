/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <syslog.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <grp.h>
#include <pwd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "base/lib/auth.h"
#include "base/lib/ll.syslog.h"
#include "batch/lib/rpc.h"
#include "batch/sbd/sbd.h"
#include "batch/lib/wire.h"
#include "batch/sbd/snamespace.h"

static struct sbd_job *sbd_job_create(const struct wire_job_start *ws)
{
    struct sbd_job *job = calloc(1, sizeof(struct sbd_job));
    if (job == NULL) {
        LL_ERR("job=%ld calloc sbd_job failed", ws->job_id);
        return NULL;
    }

    job->job_id = ws->job_id;
    job->pid = -1;
    job->pgid = -1;
    job->uid = (uid_t) ws->uid;
    job->gid = (gid_t) ws->gid;
    job->umask = ws->umask;
    job->flags = ws->flags;
    job->host_rank = ws->host_rank;
    job->ncpus = ws->ncpus;
    job->mem_mb = ws->mem_mb;
    job->app_port = ws->app_port;  /* ext_port is picked by snamespace_setup() */
    ll_strlcpy(job->token_env, ws->token_env, sizeof(job->token_env));
    ll_strlcpy(job->token, ws->token, sizeof(job->token));

    ll_strlcpy(job->user, ws->username, sizeof(job->user));
    ll_strlcpy(job->user_home, ws->home_dir, sizeof(job->user_home));
    ll_strlcpy(job->command, ws->command, sizeof(job->command));
    ll_strlcpy(job->job_name, ws->job_name, sizeof(job->job_name));
    ll_strlcpy(job->queue, ws->queue, sizeof(job->queue));
    ll_strlcpy(job->hosts, ws->hosts, sizeof(job->hosts));
    ll_strlcpy(job->in_file, ws->in_file, sizeof(job->in_file));
    ll_strlcpy(job->out_file, ws->out_file, sizeof(job->out_file));
    ll_strlcpy(job->err_file, ws->err_file, sizeof(job->err_file));
    if (ws->cwd[0] == 0)
        ll_strlcpy(job->user_cwd, ws->home_dir, sizeof(job->user_cwd));
    else
        ll_strlcpy(job->user_cwd, ws->cwd, sizeof(job->user_cwd));
    ll_strlcpy(job->gpu_assigned, ws->gpu_assigned, sizeof(job->gpu_assigned));
    job->terminate_time = ws->term_time;
    job->terminate_kill_time = 0;

    /* pipeline state */
    job->pid_acked = false;
    job->time_pid_acked = 0;
    job->reply_last_send = 0;
    job->finish_acked = false;
    job->time_finish_acked = 0;
    job->finish_last_send = 0;
    job->exit_status = 0;
    job->exit_status_valid = false;

    /* invariants */
    assert(job->user[0] != 0);
    assert(job->user_home[0] != 0);
    assert(job->user_cwd[0] != 0);

    LL_INFO("job=%ld flags=%s user=%s home=%s cwd=%s", job->job_id,
            (job->flags & JOB_FLAG_SERVICE) ? "SERVICE" : "BATCH",
            job->user, job->user_home, job->user_cwd);

    return job;
}
static struct sbd_job *sbd_job_find(int64_t job_id)
{
    char job_key[LL_BUFSIZ_32];

    snprintf(job_key, sizeof(job_key), "%ld", job_id);
    return ll_hash_search(sbd_job_hash, job_key);
}

/* Capture errno before calling.
 * Logging and other helpers may overwrite it.
 */
/* Endpoint port for a new service job: SVC_PORT_BASE + the lowest slot
 * no live job on this host holds. The new job is not in sbd_job_list
 * yet; finished jobs stay there until finish ack, which is also when
 * their netns is destroyed, so their slot stays taken until then.
 * Jobs recovered after a restart carry ext_port from the state file.
 */
static int32_t svc_port_pick(void)
{
    for (uint32_t slot = 0; slot < SVC_NET_NSLOTS; slot++) {
        int32_t port = SVC_PORT_BASE + (int32_t) slot;
        struct ll_list_entry *e;

        for (e = sbd_job_list.head; e != NULL; e = e->next) {
            const struct sbd_job *j = (const struct sbd_job *) e;
            if (j->ext_port == port)
                break;
        }

        if (e == NULL)
            return port;
    }

    LL_ERRX("no free service slot, %u in use", SVC_NET_NSLOTS);
    errno = EADDRINUSE;
    return -1;
}

static int sbd_job_new_reply_err(int64_t job_id, int err)
{
    struct wire_job_reply r;

    memset(&r, 0, sizeof(r));
    r.job_id = job_id;
    r.pid = 0;
    r.pgid = 0;
    // tell mbd to put the job back to pend
    r.state = JOB_PENDING;

    if (sbd_send_msg(BATCH_NEW_JOB_REPLY, err, &r, LL_BUFSIZ_1K,
                     (bool_t(*)(XDR *, void *)) xdr_wire_job_reply) < 0) {
        LL_ERR("job=%ld error reply enqueue failed", job_id);
        return -1;
    }
    return 0;
}

static int set_job_env(const struct sbd_job *job)
{
    char val[LL_BUFSIZ_64];

    /* LL_JOBID */
    snprintf(val, sizeof(val), "%ld", job->job_id);
    if (setenv("LL_JOBID", val, 1) < 0)
        return -1;

    /* LL_JOBPID */
    snprintf(val, sizeof(val), "%d", getpid());
    if (setenv("LL_JOBPID", val, 1) < 0)
        return -1;

    /* LL_JOBNAME */
    if (setenv("LL_JOBNAME", job->job_name, 1) < 0)
        return -1;

    /* LL_QUEUE */
    if (setenv("LL_QUEUE", job->queue, 1) < 0)
        return -1;

    /* LL_HOSTS: scheduler allocation string "hostA:4,hostB:4" */
    if (job->hosts[0] != 0) {
        if (setenv("LL_HOSTS", job->hosts, 1) < 0)
            return -1;
    }

    /* LL_HEAD_HOST, LL_HOST_RANK, LL_NHOSTS: the first host of the
     * allocation, this host's index in it, the number of hosts */
    if (job->hosts[0] != 0) {
        char head[MAXHOSTNAMELEN];
        size_t n = strcspn(job->hosts, ":,");
        if (n >= sizeof(head))
            n = sizeof(head) - 1;
        memcpy(head, job->hosts, n);
        head[n] = 0;
        if (setenv("LL_HEAD_HOST", head, 1) < 0)
            return -1;

        snprintf(val, sizeof(val), "%d", job->host_rank);
        if (setenv("LL_HOST_RANK", val, 1) < 0)
            return -1;

        int nhosts = 1;
        for (const char *p = job->hosts; *p != 0; p++) {
            if (*p == ',')
                nhosts++;
        }
        snprintf(val, sizeof(val), "%d", nhosts);
        if (setenv("LL_NHOSTS", val, 1) < 0)
            return -1;
    }

    /* LL_NCPUS: the cpus the job has on this host, for the script to
     * hand to the application: myapp --workers $LL_NCPUS */
    snprintf(val, sizeof(val), "%d", job->ncpus);
    if (setenv("LL_NCPUS", val, 1) < 0)
        return -1;

    /* CUDA_VISIBLE_DEVICES: the ids mbd assigned on this host. A job
     * of one host, or a job on every host, each host gets its own. A
     * multi-host job started on its first host only does not get it:
     * the processes it starts on its other hosts would not see it, and
     * the ids of the first host mean nothing there. Such a job runs
     * exclusive and uses all the gpus, see llb.hosts(5) */
    int own_gpus = 0;
    if (strchr(job->hosts, ',') == NULL)
        own_gpus = 1;
    if (job->flags & JOB_FLAG_EVERY_HOST)
        own_gpus = 1;
    if (job->gpu_assigned[0] != 0 && own_gpus) {
        if (setenv("CUDA_VISIBLE_DEVICES", job->gpu_assigned, 1) < 0)
            return -1;
    }

    /* LL_JOBDIR */
    char job_dir[PATH_MAX + LL_BUFSIZ_32];
    snprintf(job_dir, sizeof(job_dir), "%s/%ld", sbd_job_dir, job->job_id);
    if (setenv("LL_JOBDIR", job_dir, 1) < 0)
        return -1;

    /* service: the port the app must listen on inside the job netns,
     * COMMAND uses it as $LL_SVC_PORT
     */
    if (job->app_port > 0) {
        snprintf(val, sizeof(val), "%d", job->app_port);
        if (setenv("LL_SVC_PORT", val, 1) < 0)
            return -1;
    }

    /* service token: environment only, never argv, so ps cannot see
     * it. LL_SVC_TOKEN always, TOKEN_ENV for apps reading a fixed name.
     */
    if (job->token[0] != 0) {
        if (setenv("LL_SVC_TOKEN", job->token, 1) < 0)
            return -1;
    }
    if (job->token_env[0] != 0 && job->token[0] != 0) {
        if (setenv(job->token_env, job->token, 1) < 0)
            return -1;
    }

    char ll_conf_dir[PATH_MAX + LL_BUFSIZ_32];
    snprintf(ll_conf_dir, PATH_MAX, "%s", getenv("LL_CONF_DIR"));
    if (setenv("LL_CONF_DIR", ll_conf_dir, 1) < 0)
        return -1;

    LL_DEBUG("job=%ld LL_JOBID=%ld LL_JOBPID=%d LL_QUEUE=%s LL_JOBNAME=%s "
             "LL_HOSTS=%s LL_JOBDIR=%s",
             job->job_id, job->job_id, getpid(), job->queue, job->job_name,
             job->hosts, job_dir);

    return 0;
}

static int set_user_id(const struct sbd_job *job)
{
    LL_INFO("job=%ld switching to uid=%d gid=%d user=%s", job->job_id, job->uid,
            job->gid, job->user);

    if (initgroups(job->user, job->gid) < 0) {
        LL_ERR("initgroups job=%ld failed uid=%d name=%s group=%d", job->job_id,
               job->uid, job->user, job->gid);
        return -1;
    }

    if (setgid(job->gid) < 0) {
        LL_ERR("setgid job=%ld failed user=%d name=%s group=%d", job->job_id,
               job->uid, job->user, job->gid);
        return -1;
    }

    if (setuid(job->uid) < 0) {
        LL_ERR("setuid job=%ld failed user=%d name=%s group=%d", job->job_id,
               job->uid, job->user, job->gid);
        return -1;
    }

    return 0;
}

static int cd_work_dir(const struct sbd_job *job)
{
    // Attempt to enter the decoded execution working directory
    LL_INFO("job=%ld entering work directory %s", job->job_id, job->user_cwd);

    if (chdir(job->user_cwd) < 0) {
        // Primary cwd failed fall back to /tmp
        LL_ERR("job=%ld chdir=%s failed, trying /tmp", job->job_id,
               job->user_cwd);

        if (chdir("/tmp") < 0) {
            // Fallback also failed cannot establish a safe working directory
            LL_ERR("job=%ld chdir(/tmp) failed", job->job_id);
            return -1;
        }
    }

    return 0;
}

/* %J and %I: the job id, %R: the rank of this host, 0 unless the job
 * runs on every host */
static int expand_stdio_path(const struct sbd_job *job, const char *tmpl,
                             char *out, size_t outsz)
{
    if (tmpl == NULL || out == NULL || outsz == 0) {
        LL_ERR("expand_stdio_path: invalid arguments");
        errno = EINVAL;
        return -1;
    }

    size_t pos = 0;
    for (size_t i = 0; tmpl[i] != 0; i++) {
        if (tmpl[i] != '%') {
            if (pos + 1 >= outsz) {
                errno = ENAMETOOLONG;
                return -1;
            }
            out[pos++] = tmpl[i];
            continue;
        }
        if (tmpl[i + 1] == 0) {
            if (pos + 1 >= outsz) {
                errno = ENAMETOOLONG;
                return -1;
            }
            out[pos++] = '%';
            continue;
        }
        if (tmpl[i + 1] == 'J' || tmpl[i + 1] == 'I') {
            int n = snprintf(out + pos, outsz - pos, "%ld", job->job_id);
            if (n < 0 || (size_t) n >= outsz - pos) {
                errno = ENAMETOOLONG;
                return -1;
            }
            pos += (size_t) n;
            i++;
            continue;
        }
        if (tmpl[i + 1] == 'R') {
            int n = snprintf(out + pos, outsz - pos, "%d", job->host_rank);
            if (n < 0 || (size_t) n >= outsz - pos) {
                errno = ENAMETOOLONG;
                return -1;
            }
            pos += (size_t) n;
            i++;
            continue;
        }
        if (pos + 2 >= outsz) {
            errno = ENAMETOOLONG;
            return -1;
        }
        out[pos++] = '%';
        out[pos++] = tmpl[i + 1];
        i++;
    }
    if (pos >= outsz) {
        errno = ENAMETOOLONG;
        return -1;
    }
    out[pos] = 0;
    return 0;
}

static int define_regular_stdio(const struct sbd_job *job,
                                char *stdin_path,
                                char *stdout_path,
                                char *stderr_path)
{
    char expanded[PATH_MAX];

    snprintf(stdin_path, PATH_MAX, "%s",
             job->in_file[0] ? job->in_file : "/dev/null");

    /* a job on every host: a file per host, as stdout.%J.%R, the
     * copies share the job id */
    snprintf(stdout_path, PATH_MAX, "stdout.%ld", job->job_id);
    if (job->flags & JOB_FLAG_EVERY_HOST)
        snprintf(stdout_path, PATH_MAX, "stdout.%ld.%d", job->job_id,
                 job->host_rank);
    if (job->out_file[0] != 0) {
        if (expand_stdio_path(job, job->out_file,
                              expanded, sizeof(expanded)) < 0)
            return -1;
        snprintf(stdout_path, PATH_MAX, "%s", expanded);
    }

    snprintf(stderr_path, PATH_MAX, "stderr.%ld", job->job_id);
    if (job->flags & JOB_FLAG_EVERY_HOST)
        snprintf(stderr_path, PATH_MAX, "stderr.%ld.%d", job->job_id,
                 job->host_rank);
    if (job->err_file[0] != 0) {
        if (expand_stdio_path(job, job->err_file,
                              expanded, sizeof(expanded)) < 0)
            return -1;
        snprintf(stderr_path, PATH_MAX, "%s", expanded);
    }

    return 0;
}

static int define_service_stdio(const struct sbd_job *job,
                                char *stdin_path,
                                char *stdout_path,
                                char *stderr_path)
{
    char expanded[PATH_MAX];

    snprintf(stdin_path, PATH_MAX, "%s",
             job->in_file[0] ? job->in_file : "/dev/null");

    int cc;
    if (job->out_file[0] != 0) {
        if (expand_stdio_path(job, job->out_file,
                              expanded, sizeof(expanded)) < 0)
            return -1;
        snprintf(stdout_path, PATH_MAX, "%s", expanded);
    } else {
        cc = snprintf(stdout_path, PATH_MAX, "%s/%ld/stdout",
                      sbd_job_dir, job->job_id);
        if (cc < 0 || cc >= PATH_MAX)
            return -1;
    }

    if (job->err_file[0] != 0) {
        if (expand_stdio_path(job, job->err_file,
                              expanded, sizeof(expanded)) < 0)
            return -1;
        snprintf(stderr_path, PATH_MAX, "%s", expanded);
    } else {
        cc = snprintf(stderr_path, PATH_MAX, "%s/%ld/stderr",
                      sbd_job_dir, job->job_id);
        if (cc < 0 || cc >= PATH_MAX)
            return -1;
    }

    return 0;
}

static int redirect_stdio_paths(const struct sbd_job *job,
                                const char *stdin_path,
                                const char *stdout_path,
                                const char *stderr_path)
{
    int fd;

    LL_DEBUG("job=%ld stdin=%s stdout=%s stderr=%s",
             job->job_id, stdin_path, stdout_path, stderr_path);

    /* ---------- stdin ---------- */
    fd = open(stdin_path, O_RDONLY);
    if (fd < 0) {
        LL_ERR("job=%ld open(stdin=%s) failed: %m",
               job->job_id, stdin_path);
        return -1;
    }

    if (dup2(fd, STDIN_FILENO) < 0) {
        LL_ERR("job=%ld dup2(stdin) failed: %m", job->job_id);
        close(fd);
        return -1;
    }

    close(fd);

    /* ---------- stdout ---------- */
    fd = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        LL_ERR("job=%ld open(stdout=%s) failed: %m",
               job->job_id, stdout_path);
        return -1;
    }

    if (dup2(fd, STDOUT_FILENO) < 0) {
        LL_ERR("job=%ld dup2(stdout) failed: %m", job->job_id);
        close(fd);
        return -1;
    }

    /*
     * stdout and stderr may intentionally refer to the same file.
     * In that case duplicate the already-open stdout descriptor so
     * both streams share the same open file description.
     */
    if (strcmp(stdout_path, stderr_path) == 0) {
        if (dup2(fd, STDERR_FILENO) < 0) {
            LL_ERR("job=%ld dup2(stderr) failed: %m", job->job_id);
            close(fd);
            return -1;
        }

        close(fd);
        return 0;
    }

    close(fd);

    /* ---------- stderr ---------- */
    fd = open(stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        LL_ERR("job=%ld open(stderr=%s) failed: %m",
               job->job_id, stderr_path);
        return -1;
    }

    if (dup2(fd, STDERR_FILENO) < 0) {
        LL_ERR("job=%ld dup2(stderr) failed: %m", job->job_id);
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

static int redirect_stdio(const struct sbd_job *job)
{
    char stdin_path[PATH_MAX];
    char stdout_path[PATH_MAX];
    char stderr_path[PATH_MAX];

    if (job->flags & JOB_FLAG_SERVICE) {
        if (define_service_stdio(job, stdin_path,
                                 stdout_path, stderr_path) < 0)
            return -1;
    } else {
        if (define_regular_stdio(job, stdin_path,
                                 stdout_path, stderr_path) < 0)
            return -1;
    }

    return redirect_stdio_paths(job,
                                stdin_path,
                                stdout_path,
                                stderr_path);
}

static void child_exec_job(struct sbd_job *job)
{
    char tag[LL_BUFSIZ_64];
    snprintf(tag, sizeof(tag), "child job=%ld", job->job_id);
    // tag the logfile messages saying who we are as we share
    // the log file with parent and other children
    ll_setlogtag(tag);

    LL_INFO("job=%ld starting: command=<%s>", job->job_id, job->command);

    // Populate the job environment (LSB_*, user env, etc).
    if (set_job_env(job) < 0) {
        LL_ERR("set job env failed for job=%ld", job->job_id);
        _exit(127);
    }

    if (job->flags & JOB_FLAG_SERVICE) {
        if (snamespace_enter_job(job) < 0) {
            LL_ERR("job=%ld enter network namespace failed", job->job_id);
            _exit(127);
        }
        LL_DEBUG("job=%ld entered name space svc%ld", job->job_id, job->job_id);
    }
    // Drop privileges before touching user paths.
    if (set_user_id(job) < 0) {
        LL_ERR("set ids failed job=%ld pid=%d pgid=%d", job->job_id, job->pid,
               job->pgid);
        _exit(127);
    }

    // Apply umask for the job.
    umask(job->umask);

    if (cd_work_dir(job) < 0) {
        LL_ERR("job=%ld failed to enter cwd %s (and /tmp fallback)",
               job->job_id, job->user_cwd);
        _exit(127);
    }

    char jobfile[PATH_MAX];
    int l = snprintf(jobfile, sizeof(jobfile), "%s/%ld/job.sh", sbd_job_dir,
                     job->job_id);
    if (l < 0 || l >= (int) sizeof(jobfile)) {
        LL_ERR("job=%ld jobfile path too long", job->job_id);
        _exit(127);
    }

    // After stdio redirection, STDERR_FILENO becomes the user's
    // stderr file. Disable stderr mirroring so daemon logs do
    // not leak into job output.
    // ll_set_log_to_stderr(0);

    if (redirect_stdio(job) < 0)
        _exit(127);

    char *argv[2];
    argv[0] = jobfile;
    argv[1] = NULL;

    execv(argv[0], argv);

    LL_ERR("job=%ld execv(%s) failed", job->job_id, argv[0]);
    _exit(127);
}

void reset_except_fd(int except_fd)
{
    DIR *d = opendir("/proc/self/fd");
    if (!d) {
        //* fallback
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0)
            maxfd = 1024;
        for (int fd = 3; fd < (int) maxfd; fd++) {
            if (fd != except_fd)
                close(fd);
        }
        return;
    }
    int dfd = dirfd(d);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        int fd = atoi(e->d_name);
        if (fd >= 3 && fd != except_fd && fd != dfd)
            close(fd);
    }
    closedir(d);
}

static int spawn_job(struct sbd_job *job)
{
    LL_DEBUG("enter job=%ld", job->job_id);
    pid_t pid = fork();
    if (pid < 0) {
        LL_ERR("fork failed for job=%ld", job->job_id);
        return -1;
    }

    if (pid == 0) {
        // child becomes leader of its own group
        setpgid(0, 0);

        // child enters its cgroup while still root, before job.sh can
        // fork anything. The parent does the same, whichever runs first
        // wins. On failure log and continue: the job runs in its process
        // group only and a process that calls setsid() escapes job
        // control and the job liveness check.
        if (cgroup_job_assign(job, getpid()) < 0)
            LL_ERR("job=%ld child not in its cgroup, process group only",
                   job->job_id);

        // child goes and runs the job
        chan_close(sbd_timer_chan);
        chan_close(sbd_mbd_chan);
        int log_fd = ll_getlogfd();
        reset_except_fd(log_fd);
        reset_signals();

        // Now run... the spec used by the job is a copy
        // of the spec sent by mbd
        child_exec_job(job);
        _exit(127); /* not reached unless exec fails */
    }

    // parent: before sbd reads its next message, which may be a signal
    // for this job, the job has its process group and is in its cgroup.
    // The child does the same setpgid() and cgroup assign, whichever
    // runs first wins.
    setpgid(pid, pid);
    if (cgroup_job_assign(job, pid) < 0)
        LL_ERR("job=%ld pid=%d not in its cgroup, signals go to its "
               "process group",
               job->job_id, (int) pid);

    job->pid = pid;
    job->pgid = pid;

    LL_INFO("job=%ld pid=%d command=<%s>", job->job_id, job->pid, job->command);

    return 0;
}

static int make_job_dir(struct sbd_job *job)
{
    char job_dir[PATH_MAX];

    int l =
        snprintf(job_dir, sizeof(job_dir), "%s/%ld", sbd_job_dir, job->job_id);
    if (l < 0 || l >= (int) sizeof(job_dir)) {
        LL_ERR("job=%ld job_dir too long", job->job_id);
        return -1;
    }

    if (mkdir(job_dir, 0700) < 0 && errno != EEXIST) {
        LL_ERR("job=%ld mkdir(%s) failed", job->job_id, job_dir);
        return -1;
    }

    if (chmod(job_dir, 0700) < 0) {
        LL_ERR("job=%ld chmod(%s) failed", job->job_id, job_dir);
        return -1;
    }

    if (chown(job_dir, job->uid, job->gid) < 0) {
        LL_ERR("job=%ld chown to uid=%d of %s failed", job->job_id, job->uid,
               job_dir);
        return -1;
    }

    LL_INFO("job=%ld jobdir=%s uid=%d gid=%d", job->job_id, job_dir, job->uid,
            job->gid);

    return 0;
}

static int make_state_dir(struct sbd_job *job)
{
    char state_dir[PATH_MAX];

    int l = snprintf(state_dir, sizeof(state_dir), "%s/%ld", sbd_state_dir,
                     job->job_id);
    if (l < 0 || (size_t) l >= sizeof(state_dir)) {
        errno = ENAMETOOLONG;
        LL_ERR("job state dir path too long job=%ld", job->job_id);
        return -1;
    }

    if (mkdir(state_dir, 0700) < 0 && errno != EEXIST) {
        LL_ERR("job=%ld mkdir=%s failed", job->job_id, state_dir);
        return -1;
    }

    LL_INFO("job=%ld job state dir=%s uid=%d gid=%d", job->job_id, state_dir,
            job->uid, job->gid);

    return 0;
}

void sbd_job_new(XDR *xdrs)
{
    struct wire_job_start ws;
    memset(&ws, 0, sizeof(ws));

    if (!xdr_wire_job_start(xdrs, &ws)) {
        LL_ERRX("xdr_wire_job_start failed");
        xdr_free((xdrproc_t) xdr_wire_job_start, &ws);
        sbd_chan_shutdown(sbd_mbd_chan);
        return;
    }

    LL_DEBUG("enter job=%ld", ws.job_id);

    /* duplicate NEW_JOB: echo our current view back */
    struct sbd_job *job = sbd_job_find(ws.job_id);
    if (job != NULL) {
        LL_WARNINGX("duplicate BATCH_NEW_JOB job=%ld pid=%d", job->job_id,
                   job->pid);
        if (sbd_job_new_reply(job) < 0)
            LL_ERR("job=%ld enqueue duplicate reply failed", job->job_id);
        goto out;
    }

    job = sbd_job_create(&ws);
    if (job == NULL) {
        int err = errno;
        sbd_job_new_reply_err(ws.job_id, err);
        LL_ERRX("job=%ld sbd_job_create failed", ws.job_id);
        goto out;
    }

    LL_DEBUG("job=%ld job created", job->job_id);

    /* the uid and the name the client sent must be the same user on
     * this host, initgroups() takes the groups by name. Unknown or
     * different: we do not know the truth, reject, mbd retries
     * elsewhere */
    struct passwd *pw = getpwuid2(job->uid);
    if (pw == NULL) {
        sbd_job_new_reply_err(ws.job_id, ENOENT);
        LL_ERRX("job=%ld uid=%d unknown on this host, rejected",
                job->job_id, job->uid);
        free(job);
        goto out;
    }
    if (strcmp(pw->pw_name, job->user) != 0) {
        sbd_job_new_reply_err(ws.job_id, EPERM);
        LL_ERRX("job=%ld uid=%d is %s on this host, not %s, rejected",
                job->job_id, job->uid, pw->pw_name, job->user);
        free(job);
        goto out;
    }

    if (make_job_dir(job) < 0) {
        int err = errno;
        sbd_job_new_reply_err(ws.job_id, err);
        LL_ERR("job=%ld failed to make working directory", job->job_id);
        free(job);
        goto out;
    }

    if (make_state_dir(job) < 0) {
        int err = errno;
        sbd_job_new_reply_err(ws.job_id, err);
        LL_ERR("job=%ld failed to make state directory", job->job_id);
        sbd_job_file_remove(job);
        free(job);
        goto out;
    }

    if (sbd_job_script_write(job, &ws.script) < 0) {
        int err = errno;
        sbd_job_new_reply_err(ws.job_id, err);
        LL_ERR("job=%ld script write failed", ws.job_id);
        sbd_job_file_remove(job);
        sbd_job_state_remove(job);
        free(job);
        goto out;
    }

    if (cgroup_job_create(job))
        LL_ERR("job=%ld cgroup_create failed, continuing", job->job_id);

    if (job->flags & JOB_FLAG_SERVICE) {
        job->ext_port = svc_port_pick();
        if (job->ext_port < 0 || snamespace_setup(job) < 0) {
            int err = errno;
            LL_ERR("job=%ld namespace setup failed", job->job_id);
            sbd_job_new_reply_err(ws.job_id, err);
            sbd_job_file_remove(job);
            sbd_job_state_remove(job);
            cgroup_job_destroy(job);
            free(job);
            goto out;
        }
    }

    if (spawn_job(job) < 0) {
        int err = errno;
        sbd_job_new_reply_err(ws.job_id, err);
        LL_ERR("job=%ld spawn failed", ws.job_id);
        sbd_job_file_remove(job);
        sbd_job_state_remove(job);
        cgroup_job_destroy(job);
        if (job->flags & JOB_FLAG_SERVICE)
            snamespace_destroy_job(job);
        free(job);
        goto out;
    }

    sbd_job_insert(job);

    if (sbd_job_state_write(job) < 0) {
        LL_ERRX("job=%ld state write failed", job->job_id);
        sbd_fatal(SBD_FATAL_STORAGE);
    }

    if (sbd_job_new_reply(job) < 0) {
        LL_ERR("job=%ld enqueue reply failed", job->job_id);
        goto out;
    }

    job->reply_last_send = time(NULL);

out:
    xdr_free((xdrproc_t) xdr_wire_job_start, &ws);
}

void sbd_job_insert(struct sbd_job *job)
{
    char keybuf[32];
    enum ll_hash_status rc;

    snprintf(keybuf, sizeof(keybuf), "%ld", job->job_id);

    rc = ll_hash_insert(sbd_job_hash, keybuf, job, 0);
    if (rc != LL_HASH_INSERTED) {
        LL_ERR("ll_hash_insert failed for job=%ld", job->job_id);
        return;
    }

    ll_list_append(&sbd_job_list, &job->list);
}

int sbd_job_script_write(struct sbd_job *job,
                         const struct wire_job_script *script)
{
    char path[PATH_MAX];
    char tmp[PATH_MAX];

    int n =
        snprintf(path, sizeof(path), "%s/%ld/job.sh", sbd_job_dir, job->job_id);
    if (n < 0 || n >= (int) sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (n < 0 || n >= (int) sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        LL_ERR("job=%ld open %s failed: %m", job->job_id, tmp);
        return -1;
    }

    if (write_all(fd, script->data, (size_t) script->len) < 0) {
        LL_ERR("job=%ld write %s failed: %m", job->job_id, tmp);
        close(fd);
        unlink(tmp);
        return -1;
    }

    if (fsync(fd) < 0) {
        LL_ERR("job=%ld fsync %s failed: %m", job->job_id, tmp);
        close(fd);
        unlink(tmp);
        return -1;
    }

    if (close(fd) < 0) {
        LL_ERR("job=%ld close %s failed: %m", job->job_id, tmp);
        unlink(tmp);
        return -1;
    }

    if (chmod(tmp, 0700) < 0) {
        LL_ERR("job=%ld chmod %s failed: %m", job->job_id, tmp);
        unlink(tmp);
        return -1;
    }

    if (chown(tmp, job->uid, job->gid) < 0) {
        LL_ERR("job=%ld chown uid=%d %s failed: %m", job->job_id, job->uid,
               tmp);
        unlink(tmp);
        return -1;
    }

    if (rename(tmp, path) < 0) {
        LL_ERR("job=%ld rename %s -> %s failed: %m", job->job_id, tmp, path);
        unlink(tmp);
        return -1;
    }

    fsync_dir(sbd_job_dir);

    return 0;
}

struct sbd_job *sbd_job_lookup(int64_t job_id)
{
    struct sbd_job *job = sbd_job_find(job_id);

    if (job == NULL)
        LL_ERRX("job=%ld not found in sbd", job_id);

    return job;
}

/* -----------------------------------------------------------------------
 * job new reply  (sbd -> mbd: pid/pgid after fork)
 * ----------------------------------------------------------------------- */

int sbd_job_new_reply(struct sbd_job *job)
{
    if (!sbd_mbd_link_ready()) {
        LL_INFO("mbd link not ready EAGAIN job=%ld", job->job_id);
        return -1;
    }

    struct wire_job_reply r;

    memset(&r, 0, sizeof(r));
    r.job_id = job->job_id;
    r.pid = job->pid;
    r.pgid = job->pgid;
    r.state = JOB_RUNNING;
    r.ext_port = job->ext_port;

    if (sbd_send_msg(BATCH_NEW_JOB_REPLY, MBD_OK, &r, LL_BUFSIZ_1K,
                     (bool_t(*)(XDR *, void *)) xdr_wire_job_reply) < 0) {
        LL_ERR("job=%ld sbd_send_msg failed", job->job_id);
        return -1;
    }

    LL_INFO("job=%ld pid=%d pgid=%d ext_port=%d enqueued", job->job_id,
            job->pid, job->pgid, job->ext_port);
    return 0;
}

/* -----------------------------------------------------------------------
 * job new ack  (mbd -> sbd: mbd committed pid/pgid)
 * ----------------------------------------------------------------------- */
void sbd_job_new_reply_ack(XDR *xdrs)
{
    struct wire_job_ack ack;
    memset(&ack, 0, sizeof(ack));

    if (!xdr_wire_job_ack(xdrs, &ack)) {
        LL_ERR("xdr_wire_job_ack decode failed");
        return;
    }

    LL_DEBUG("enter job=%ld", ack.job_id);

    struct sbd_job *job = sbd_job_lookup(ack.job_id);
    if (job == NULL) {
        LL_ERR("new_job_ack for unknown job=%ld", ack.job_id);
        return;
    }

    if (job->pid_acked == true) {
        LL_DEBUG("job=%ld duplicate pid ack", job->job_id);
        return;
    }

    job->pid_acked = true;
    job->time_pid_acked = time(NULL);

    if (sbd_job_state_write(job) < 0) {
        LL_ERRX("job=%ld state write failed", job->job_id);
        sbd_fatal(SBD_FATAL_STORAGE);
        return;
    }

    LL_INFO("job=%ld pid=%d pgid=%d pid acked by mbd", job->job_id, job->pid,
            job->pgid);

    assert(job->finish_acked == false);
}

/* -----------------------------------------------------------------------
 * job finish  (sbd -> mbd: job exited)
 * ----------------------------------------------------------------------- */

int sbd_job_finish(struct sbd_job *job)
{
    if (!sbd_mbd_link_ready()) {
        LL_INFO("mbd link not ready, EAGAIN skip job=%ld", job->job_id);
        return -1;
    }

    if (!job->pid_acked) {
        LL_ERR("job=%ld not pid_acked before? (bug)", job->job_id);
        assert(0);
        return -1;
    }

    if (job->finish_acked) {
        LL_ERR("job=%ld finish_acked already sent (bug)", job->job_id);
        assert(0);
        return -1;
    }

    if (!job->exit_status_valid) {
        LL_ERR("job=%ld finish without exit_status (bug)", job->job_id);
        assert(0);
        return -1;
    }

    int new_state;
    if (WIFEXITED(job->exit_status) && WEXITSTATUS(job->exit_status) == 0) {
        new_state = JOB_SUCCESS;
    } else {
        new_state = JOB_FAILURE;
    }

    // Collect job resources from the cgroup
    cgroup_job_collect(job);

    struct wire_job_finish f;
    memset(&f, 0, sizeof(f));

    f.job_id = job->job_id;
    f.state = new_state;
    f.exit_status = job->exit_status;

    f.mem_mb = job->res_usage.mem_mb;
    f.swap_mb = job->res_usage.swap_mb;
    f.cpu_time = job->res_usage.cpu_time;

    if (sbd_send_msg(BATCH_JOB_FINISH, MBD_OK, &f, LL_BUFSIZ_1K,
                     (bool_t(*)(XDR *, void *)) xdr_wire_job_finish) < 0) {
        LL_ERR("job=%ld sbd_job_finish sbd_send_msg failed", job->job_id);
        return -1;
    }

    LL_INFO("job=%ld pid=%d finish enqueued exit_status=%d", job->job_id,
            job->pid, job->exit_status);
    return 0;
}

/* -----------------------------------------------------------------------
 * job finish ack  (mbd -> sbd: mbd committed finish)
 * ----------------------------------------------------------------------- */

void sbd_job_finish_ack(XDR *xdrs)
{
    struct wire_job_ack ack;
    memset(&ack, 0, sizeof(ack));

    if (!xdr_wire_job_ack(xdrs, &ack)) {
        LL_ERR("xdr_wire_job_ack decode failed");
        return;
    }

    LL_DEBUG("enter job=%ld", ack.job_id);

    if (ack.ack_op != BATCH_JOB_FINISH) {
        LL_ERR("finish ack mismatch: ack_op=%d job=%ld", ack.ack_op,
               ack.job_id);
        abort();
        return;
    }

    struct sbd_job *job = sbd_job_lookup(ack.job_id);
    if (job == NULL) {
        LL_ERR("job_finish_ack: unknown job=%ld", ack.job_id);
        return;
    }

    if (job->finish_acked) {
        LL_DEBUG("job=%ld duplicate finish ack ignored", job->job_id);
        return;
    }

    if (!job->exit_status_valid) {
        LL_ERRX("job=%ld finish ack but exit_status not captured (bug)",
                job->job_id);
        sbd_fatal(SBD_FATAL_INVARIANT);
        return;
    }

    job->finish_acked = true;
    job->time_finish_acked = time(NULL);

    if (sbd_job_state_write(job) < 0) {
        LL_ERRX("job=%ld state write failed", job->job_id);
        sbd_fatal(SBD_FATAL_STORAGE);
        return;
    }

    /* Keep finished job files on disk for local sbd debugging.
     * The job is removed from memory after finish ack; bounded pruning
     * will remove old finished jobs later.
     */

    char keybuf[LL_BUFSIZ_32];
    snprintf(keybuf, sizeof(keybuf), "%ld", job->job_id);
    ll_hash_remove(sbd_job_hash, keybuf);
    ll_list_remove(&sbd_job_list, &job->list);

    LL_INFO("job=%ld finish_acked and freed", job->job_id);

    cgroup_job_destroy(job);
    snamespace_destroy_job(job);
    free(job);
}

/*
 * job_signal - signal every process of the job.
 * Through its cgroup when the cgroup has processes: that reaches also
 * those that left the process group, and those left after job.sh
 * exited. Else the process group, the old school way: no cgroup, or
 * the job could not be assigned to it and its cgroup is empty.
 * SIGTERM is followed by SIGKILL after the grace if the job is still
 * there, see job_terminate_check(). A SIGTERM again keeps the first
 * deadline.
 * Returns 0 or an errno.
 */
int job_signal(struct sbd_job *job, int sig)
{
    if (sig == SIGTERM && job->terminate_kill_time == 0)
        job->terminate_kill_time = time(NULL) + 60;

    if (cgroup_job_populated(job) == 1) {
        if (cgroup_job_signal(job, sig) == 0)
            return 0;
        LL_ERR("job=%ld cgroup signal %d failed, using killpg", job->job_id,
               sig);
    }

    if (job->pgid <= 0) {
        LL_ERR("job=%ld invalid process group pgid=%d sig=%d failed",
               job->job_id, job->pgid, sig);
        return ESRCH;
    }

    if (killpg(job->pgid, sig) < 0) {
        int err = errno;
        LL_ERR("job=%ld killpg pgid=%d sig=%d failed", job->job_id,
               job->pgid, sig);
        return err;
    }

    return 0;
}

/* sig_terminates - the default action of sig ends a process */
static bool_t sig_terminates(int sig)
{
    switch (sig) {
    case SIGSTOP:
    case SIGCONT:
    case SIGTSTP:
    case SIGTTIN:
    case SIGTTOU:
    case SIGCHLD:
    case SIGURG:
    case SIGWINCH:
        return false;
    }
    return true;
}

/* job signal  (mbd -> sbd: send signal to job)
 * Every signal goes to every process of the job, see job_signal().
 * STOP/CONT freeze and thaw the cgroup, KILL is cgroup.kill.
 */
int sbd_job_signal(XDR *xdrs)
{
    struct wire_job_sig sig;

    memset(&sig, 0, sizeof(sig));

    if (!xdr_wire_job_sig(xdrs, &sig)) {
        LL_ERR("xdr_wire_job_sig decode failed");
        return -1;
    }

    LL_DEBUG("enter job=%ld signal=%d", sig.job_id, sig.sig);

    int status = MBD_OK;
    struct sbd_job *job = sbd_job_lookup(sig.job_id);
    if (job == NULL) {
        LL_ERRX("unknown job=%ld signal=%d", sig.job_id, sig.sig);
        status = ENOENT;
        goto reply;
    }

    status = job_signal(job, sig.sig);
    if (status != 0)
        goto reply;

    // job.sh already reaped: its processes left behind take the signal,
    // their end is not seen by sbd. A terminating signal on request
    // becomes the job exit status, as mbd does for kill.
    if (job->exit_status_valid && sig_terminates(sig.sig)) {
        job->exit_status = sig.sig;
        if (sbd_job_state_write(job) < 0) {
            LL_ERRX("job=%ld state write failed", job->job_id);
            sbd_fatal(SBD_FATAL_STORAGE);
        }
        LL_INFO("job=%ld job.sh reaped, exit_status=0x%x from signal",
                job->job_id, job->exit_status);
    }

reply:
    if (sbd_send_msg(BATCH_SBD_JOB_SIGNAL_REPLY, status, &sig, LL_BUFSIZ_1K,
                     (bool_t(*)(XDR *, void *)) xdr_wire_job_sig) < 0) {
        LL_ERRX("job=%ld signal reply enqueue failed status=%d", sig.job_id,
                status);
        return -1;
    }

    LL_INFO("job=%ld sig=%d status=%d", sig.job_id, sig.sig, status);

    return 0;
}

int sbd_enqueue_job_missing(int64_t job_id)
{
    struct wire_job_state js;

    memset(&js, 0, sizeof(js));
    js.job_id = job_id;
    js.state = -1;

    if (sbd_send_msg(BATCH_JOB_MISSING, MBD_OK, &js, LL_BUFSIZ_1K,
                     (bool_t(*)(XDR *, void *)) xdr_wire_job_state) < 0) {
        LL_ERR("missing job=%ld enqueue failed", job_id);
        return -1;
    }

    LL_INFO("unknown job=%ld reported to mbd", job_id);
    return 0;
}

int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t) n;
    }
    return 0;
}
