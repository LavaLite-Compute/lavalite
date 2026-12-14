/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

/*
 * bsub --every-host: the job script runs on every host of the job, one
 * copy per host, each in the job cgroup of its host. The rank of a
 * host is its index in run_hosts[], its state is job->ranks[rank],
 * see job_ranks_alloc().
 *
 * All or nothing, every host must finish:
 *   - RUN once every host sent its pid, DISP until then
 *   - a host exits non zero: the others are killed, EXIT once all
 *     of them finished. Not when the job was told to end, by a
 *     signal that ends it or its --terminate time: every host is
 *     ending already, its own way, see job_told_to_end()
 *   - a host rejects the job, or lost it: the others are killed,
 *     back to pending once all of them finished
 * While mbd waits for the hosts to finish, bjobs shows ENDING.
 *
 * The log has a JOB_RANK_FORK and a JOB_RANK_FINISH for every host, a
 * JOB_ENDING when mbd ends the job early, then the JOB_FINISH of the
 * job. Replay and compaction keep the ranks across an mbd restart.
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
    job->ranks = calloc(job->res.num_hosts, sizeof(job->ranks[0]));
    if (job->ranks == NULL) {
        LL_ERR("job=%ld calloc ranks num_hosts=%d failed", job->job_id,
               job->res.num_hosts);
        return -1;
    }

    return 0;
}

void job_ranks_free(struct job_data *job)
{
    free(job->ranks);
    job->ranks = NULL;
}

/* at every dispatch, a requeued job starts again from nothing */
void job_ranks_reset(struct job_data *job)
{
    memset(job->ranks, 0, job->res.num_hosts * sizeof(job->ranks[0]));
    job->ranks_forked = 0;
    job->ranks_done = 0;
    job->ending = END_NONE;
    job->ending_rank = 0;
    job->ending_time = 0;
    job->exit_status = 0;
    memset(&job->usage, 0, sizeof(job->usage));
}

/* the signals that end a job: bkill, the run limit, the warning of
 * --terminate. Others, STOP, CONT, ..., leave it running */
static int sig_ends_job(int sig)
{
    switch (sig) {
    case SIGTERM:
    case SIGINT:
    case SIGKILL:
    case SIGUSR1:
    case SIGUSR2:
        return 1;
    default:
        return 0;
    }
}

/* the job was told to end: its hosts end on their own, a host exiting
 * non zero is that, not a failure to kill the others for. sbd sends
 * the --terminate signals itself, mbd knows the time */
static int job_told_to_end(const struct job_data *job)
{
    if (job->flags & JOB_FLAG_TOLD_TO_END)
        return 1;
    if (job->term_time > 0 && time(NULL) >= job->term_time)
        return 1;
    return 0;
}

/* the host of rank is done with the job: record it, log it. Any job,
 * a job of one host is rank 0. f: the usage its cgroup reported, NULL
 * for a reject or a lost job */
void job_rank_done(struct job_data *job, int rank, enum rank_end end,
                   int32_t exit_status, const struct wire_job_finish *f)
{
    struct job_rank *r = &job->ranks[rank];

    r->end = end;
    r->exit_status = exit_status;
    r->end_time = time(NULL);
    if (f != NULL) {
        r->usage.mem_mb = f->mem_mb;
        r->usage.swap_mb = f->swap_mb;
        r->usage.cpu_time = f->cpu_time;
    }
    job->ranks_done++;

    job->usage.cpu_time += r->usage.cpu_time;
    if (r->usage.mem_mb > job->usage.mem_mb)
        job->usage.mem_mb = r->usage.mem_mb;
    if (r->usage.swap_mb > job->usage.swap_mb)
        job->usage.swap_mb = r->usage.swap_mb;

    event_job_rank_finish(job, rank);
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
    job->ending_rank = rank;
    job->ending_time = time(NULL);
    event_job_ending(job);

    LL_INFO("job=%ld ending=%s by rank=%d host=%s", job->job_id,
            end_str(why), rank, job->run_hosts[rank]->net.name);

    for (int i = 0; i < job->run_nhosts; i++) {
        if (job->ranks[i].end != RANK_END_NONE)
            continue;
        if (job->ranks[i].pid == 0)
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

    /* EXIT if a host exited non zero, a job told to end has no
     * ending but can have failed hosts */
    int failed = 0;
    for (int i = 0; i < job->run_nhosts; i++) {
        if (job->ranks[i].end == RANK_END_EXIT)
            failed = 1;
    }
    if (!failed)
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

    struct job_rank *rk = &job->ranks[rank];

    /* rejected, sbd did not fork */
    if (r->state == JOB_PENDING) {
        if (rk->end != RANK_END_NONE) {
            LL_INFO("job=%ld rank=%d reject duplicate", job->job_id, rank);
            job_reply_ack(host, r->job_id);
            return;
        }

        LL_ERRX("job=%ld rank=%d rejected by sbd=%s status=%d (%s)",
                job->job_id, rank, host->net.name, status, strerror(status));

        host_taint(host, job->job_id);
        job_rank_done(job, rank, RANK_END_REJECT, 0, NULL);
        every_host_end(job, END_PEND, rank);
        job_reply_ack(host, r->job_id);
        every_host_done(job);
        return;
    }

    if (rk->pid != 0 || rk->end != RANK_END_NONE) {
        LL_INFO("job=%ld rank=%d pid=%d duplicate", job->job_id, rank, r->pid);
        job_reply_ack(host, r->job_id);
        return;
    }

    rk->pid = (pid_t) r->pid;
    rk->fork_time = time(NULL);
    job->ranks_forked++;
    event_job_rank_fork(job, rank);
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

    job->pid = job->ranks[0].pid;
    job->fork_time = rk->fork_time;
    job->pid_wait_time = 0;
    if (job->run_start == 0)
        job->run_start = job->fork_time;

    LL_INFO("job=%ld running on all %d hosts pid=%d", job->job_id,
            job->run_nhosts, job->pid);
}

void every_host_finish(struct job_data *job, struct mbd_host *n,
                       const struct wire_job_finish *f)
{
    int rank = job_sbd_rank(job, n);
    assert(rank >= 0);

    if (job->ranks[rank].end != RANK_END_NONE) {
        LL_INFO("job=%ld rank=%d finish duplicate from=%s", job->job_id, rank,
                n->net.name);
        job_finish_ack(n, f->job_id);
        return;
    }

    enum rank_end end = RANK_END_DONE;
    if (f->state != 0)
        end = RANK_END_EXIT;
    job_rank_done(job, rank, end, f->exit_status, f);

    LL_INFO("job=%ld rank=%d host=%s finished state=%d exit_status=%d "
            "done=%d/%d", job->job_id, rank, n->net.name, f->state,
            f->exit_status, job->ranks_done, job->run_nhosts);

    /* the first host that fails gives the exit status of the job, and
     * the others are killed, unless the job was told to end */
    if (f->state != 0 && job->exit_status == 0)
        job->exit_status = f->exit_status;
    if (f->state != 0 && job->ending == END_NONE) {
        if (job_told_to_end(job)) {
            LL_INFO("job=%ld rank=%d exited, told to end, no kill",
                    job->job_id, rank);
        } else {
            every_host_end(job, END_EXIT, rank);
        }
    }

    job_finish_ack(n, f->job_id);
    every_host_done(job);
}

/* sbd of host n has no record of the job, see mbd_job_missing() */
void every_host_missing(struct job_data *job, struct mbd_host *n)
{
    int rank = job_sbd_rank(job, n);
    assert(rank >= 0);

    if (job->ranks[rank].end != RANK_END_NONE) {
        LL_ERRX("job=%ld rank=%d missing from sbd=%s, already done",
                job->job_id, rank, n->net.name);
        return;
    }

    LL_INFO("job=%ld rank=%d reported missing by sbd=%s", job->job_id, rank,
            n->net.name);

    job_rank_done(job, rank, RANK_END_LOST, 0, NULL);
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

        if (job->ranks[i].end != RANK_END_NONE)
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

    /* in the flags JOB_SIGNAL logs, replay and compaction keep it */
    if (sig_ends_job(ws->sig))
        job->flags |= JOB_FLAG_TOLD_TO_END;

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

        if (job->ranks[i].end != RANK_END_NONE)
            continue;
        if (job->ranks[i].pid != 0)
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
