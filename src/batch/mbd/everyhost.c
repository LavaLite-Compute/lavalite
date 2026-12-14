/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

/*
 * bsub --every-host: the job script runs on every host of the job, one
 * copy per host, each in the job cgroup of its host. The rank of a
 * host is its index in run_hosts[], the per rank state sits in the
 * parallel arrays of job_data, see job_ranks_alloc().
 *
 * All or nothing, every host must finish:
 *   - RUN once every host sent its pid, DISP until then
 *   - a host exits non zero: the others are killed, EXIT once all
 *     of them finished
 *   - a host rejects the job, or lost it: the others are killed,
 *     back to pending once all of them finished
 * While mbd waits for the hosts to finish, bjobs shows ENDING.
 *
 * The log has one JOB_FORK and one JOB_FINISH for the job, per rank
 * records come later. Across an mbd restart the pids of the other
 * hosts come back when their sbd registers, a host that finished
 * before the restart is lost: its sbd reports the job missing.
 */

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <assert.h>
#include <signal.h>

#include "base/lib/auth.h"
#include "base/lib/ll.syslog.h"
#include "batch/lib/wire.h"
#include "batch/lib/rpc.h"
#include "batch/mbd/mbd.h"

int job_every_host(const struct job_data *job)
{
    if (job->flags & JOB_FLAG_EVERY_HOST)
        return 1;
    return 0;
}

/* one slot per host the job asks for, allocated with run_hosts[] */
int job_ranks_alloc(struct job_data *job)
{
    int n = job->res.num_hosts;

    job->rank_pid = calloc(n, sizeof(job->rank_pid[0]));
    job->rank_exit = calloc(n, sizeof(job->rank_exit[0]));
    job->rank_done = calloc(n, sizeof(job->rank_done[0]));
    if (job->rank_pid == NULL || job->rank_exit == NULL
        || job->rank_done == NULL) {
        LL_ERR("job=%ld calloc ranks num_hosts=%d failed", job->job_id, n);
        job_ranks_free(job);
        return -1;
    }

    return 0;
}

void job_ranks_free(struct job_data *job)
{
    free(job->rank_pid);
    free(job->rank_exit);
    free(job->rank_done);
    job->rank_pid = NULL;
    job->rank_exit = NULL;
    job->rank_done = NULL;
}

/* at every dispatch, a requeued job starts again from nothing */
void job_ranks_reset(struct job_data *job)
{
    int n = job->res.num_hosts;

    memset(job->rank_pid, 0, n * sizeof(job->rank_pid[0]));
    memset(job->rank_exit, 0, n * sizeof(job->rank_exit[0]));
    memset(job->rank_done, 0, n * sizeof(job->rank_done[0]));
    job->ranks_forked = 0;
    job->ranks_done = 0;
    job->ending = END_NONE;
    memset(&job->usage, 0, sizeof(job->usage));
}

static const char *end_str(enum job_end why)
{
    switch (why) {
    case END_NONE:
        return "none";
    case END_EXIT:
        return "exit";
    case END_PEND:
        return "pend";
    }
    return "bad";
}

/* SIGKILL the job on one host. A disconnected host is not reached: it
 * keeps running there until its sbd comes back and finishes it, or
 * bkill -s 9 */
static void rank_kill(struct job_data *job, int rank)
{
    struct mbd_host *h = job->run_hosts[rank];

    if (h->sbd_chan < 0) {
        LL_INFO("job=%ld rank=%d host=%s disconnected, cannot kill it",
                job->job_id, rank, h->net.name);
        return;
    }

    struct wire_job_sig sig;
    memset(&sig, 0, sizeof(sig));
    sig.job_id = job->job_id;
    sig.sig = SIGKILL;
    sig.uid = mbd_mgr.uid;

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_SBD_JOB_SIGNAL;
    hdr.status = MBD_OK;

    if (enqueue_signed(h->sbd_chan, &hdr, &sig, LL_BUFSIZ_1K,
                       (bool_t(*)(XDR *, void *)) xdr_wire_job_sig) < 0) {
        LL_ERR("job=%ld rank=%d enqueue_payload failed", job->job_id, rank);
        return;
    }

    LL_INFO("job=%ld rank=%d host=%s killed", job->job_id, rank,
            h->net.name);
}

/* mbd decided the job ends: kill it on every host still running it. A
 * host with no pid yet is killed when its pid arrives, see
 * every_host_reply(). The first reason stays. */
static void every_host_end(struct job_data *job, enum job_end why, int rank)
{
    if (job->ending != END_NONE)
        return;

    job->ending = why;
    LL_INFO("job=%ld ending=%s by rank=%d host=%s", job->job_id,
            end_str(why), rank, job->run_hosts[rank]->net.name);

    for (int i = 0; i < job->run_nhosts; i++) {
        if (job->rank_done[i])
            continue;
        if (job->rank_pid[i] == 0)
            continue;
        rank_kill(job, i);
    }
}

/* every host is done: the job ends, or goes back to pending */
static void every_host_done(struct job_data *job)
{
    if (job->ranks_done < job->run_nhosts)
        return;

    if (job->ending == END_PEND) {
        LL_INFO("job=%ld all %d hosts done, back to pending", job->job_id,
                job->run_nhosts);
        job_requeue(job);
        return;
    }

    int failed = 0;
    if (job->ending == END_EXIT)
        failed = 1;
    else
        job->exit_status = 0;

    struct wire_job_finish u;
    memset(&u, 0, sizeof(u));
    u.job_id = job->job_id;
    u.state = failed;
    u.exit_status = job->exit_status;
    u.pid = job->pid;
    u.mem_mb = job->usage.mem_mb;
    u.swap_mb = job->usage.swap_mb;
    u.cpu_time = job->usage.cpu_time;

    LL_INFO("job=%ld all %d hosts done failed=%d exit_status=%d",
            job->job_id, job->run_nhosts, failed, job->exit_status);

    job_end(job, failed, &u);
}

void every_host_reply(struct job_data *job, struct mbd_host *host,
                      const struct wire_job_reply *r, int status)
{
    int rank = job_sbd_rank(job, host);
    if (rank < 0) {
        LL_ERRX("job=%ld reply from host=%s not in the job, acked",
                job->job_id, host->net.name);
        job_reply_ack(host, r->job_id);
        return;
    }

    /* rejected, sbd did not fork */
    if (r->state == JOB_PENDING) {
        if (job->rank_done[rank]) {
            LL_INFO("job=%ld rank=%d reject duplicate", job->job_id, rank);
            job_reply_ack(host, r->job_id);
            return;
        }

        LL_ERRX("job=%ld rank=%d rejected by sbd=%s status=%d (%s)",
                job->job_id, rank, host->net.name, status, strerror(status));

        host_taint(host, job->job_id);
        job->rank_done[rank] = 1;
        job->ranks_done++;
        every_host_end(job, END_PEND, rank);
        job_reply_ack(host, r->job_id);
        every_host_done(job);
        return;
    }

    if (job->rank_pid[rank] != 0 || job->rank_done[rank]) {
        LL_INFO("job=%ld rank=%d pid=%d duplicate", job->job_id, rank, r->pid);
        job_reply_ack(host, r->job_id);
        return;
    }

    job->rank_pid[rank] = (pid_t) r->pid;
    job->ranks_forked++;
    LL_INFO("job=%ld rank=%d host=%s pid=%d forked=%d/%d", job->job_id, rank,
            host->net.name, r->pid, job->ranks_forked, job->run_nhosts);

    job_reply_ack(host, r->job_id);

    /* the job is ending, this host started too late */
    if (job->ending != END_NONE) {
        rank_kill(job, rank);
        return;
    }

    /* RUN once every host sent its pid, the pid of the job is the first
     * host's. After an mbd restart the job is already forked, the pids
     * of the other hosts only come back. */
    if (job->fork_time > 0)
        return;
    if (job->ranks_forked < job->run_nhosts)
        return;

    job->pid = job->rank_pid[0];
    job->fork_time = time(NULL);
    job->pid_wait_time = 0;
    if (job->run_start == 0)
        job->run_start = job->fork_time;
    event_job_fork(job);

    LL_INFO("job=%ld running on all %d hosts pid=%d", job->job_id,
            job->run_nhosts, job->pid);
}

void every_host_finish(struct job_data *job, struct mbd_host *n,
                       const struct wire_job_finish *f)
{
    int rank = job_sbd_rank(job, n);
    assert(rank >= 0);

    if (job->rank_done[rank]) {
        LL_INFO("job=%ld rank=%d finish duplicate from=%s", job->job_id, rank,
                n->net.name);
        job_finish_ack(n, f->job_id);
        return;
    }

    job->rank_done[rank] = 1;
    job->ranks_done++;
    job->rank_exit[rank] = f->exit_status;

    job->usage.cpu_time += f->cpu_time;
    if (f->mem_mb > job->usage.mem_mb)
        job->usage.mem_mb = f->mem_mb;
    if (f->swap_mb > job->usage.swap_mb)
        job->usage.swap_mb = f->swap_mb;

    LL_INFO("job=%ld rank=%d host=%s finished state=%d exit_status=%d "
            "done=%d/%d", job->job_id, rank, n->net.name, f->state,
            f->exit_status, job->ranks_done, job->run_nhosts);

    /* the first host that fails gives the exit status of the job */
    if (f->state != 0 && job->ending == END_NONE) {
        job->exit_status = f->exit_status;
        every_host_end(job, END_EXIT, rank);
    }

    job_finish_ack(n, f->job_id);
    every_host_done(job);
}

/* sbd of host n has no record of the job, see mbd_job_missing() */
void every_host_missing(struct job_data *job, struct mbd_host *n)
{
    int rank = job_sbd_rank(job, n);
    assert(rank >= 0);

    if (job->rank_done[rank]) {
        LL_ERRX("job=%ld rank=%d missing from sbd=%s, already done",
                job->job_id, rank, n->net.name);
        return;
    }

    LL_INFO("job=%ld rank=%d reported missing by sbd=%s", job->job_id, rank,
            n->net.name);

    job->rank_done[rank] = 1;
    job->ranks_done++;
    every_host_end(job, END_PEND, rank);
    every_host_done(job);
}

/* the signal goes to every host still running the job */
int every_host_signal(struct job_data *job, const struct wire_job_sig *ws)
{
    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_SBD_JOB_SIGNAL;
    hdr.status = MBD_OK;

    int sent = 0;
    for (int i = 0; i < job->run_nhosts; i++) {
        struct mbd_host *h = job->run_hosts[i];

        if (job->rank_done[i])
            continue;

        if (h->sbd_chan < 0) {
            LL_INFO("job=%ld rank=%d unknown on disconnected host=%s "
                    "cannot signal it", job->job_id, i, h->net.name);
            continue;
        }

        if (enqueue_signed(h->sbd_chan, &hdr, (void *) ws, LL_BUFSIZ_1K,
                           (bool_t(*)(XDR *, void *)) xdr_wire_job_sig) < 0) {
            LL_ERR("job=%ld rank=%d enqueue_payload failed", job->job_id, i);
            continue;
        }
        sent++;
    }

    if (sent == 0)
        return EAGAIN;

    job->signal_time = time(NULL);
    event_job_signal(job, ws);

    LL_INFO("job=%ld sig=%d sent to %d hosts", job->job_id, ws->sig, sent);

    return MBD_OK;
}

/* a host that does not send its pid for PID_TIMEOUT, same as a job of
 * one host, see jobs_pid_timeout_check() */
void every_host_pid_timeout(struct job_data *job, time_t now)
{
    if (job->state != JOB_RUNNING)
        return;

    for (int i = 0; i < job->run_nhosts; i++) {
        struct mbd_host *h = job->run_hosts[i];

        if (job->rank_done[i])
            continue;
        if (job->rank_pid[i] != 0)
            continue;
        if (h->sbd_chan < 0)
            continue;
        if (now - job->pid_wait_time < PID_TIMEOUT)
            continue;

        LL_ERRX("job=%ld rank=%d no pid from sbd=%s in %ld secs, "
                "disconnecting it", job->job_id, i, h->net.name,
                (long) (now - job->pid_wait_time));
        mbd_sbd_disconnect(h);
    }
}
