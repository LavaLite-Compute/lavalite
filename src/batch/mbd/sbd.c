/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

#include <string.h>
#include <syslog.h>
#include <errno.h>
#include <assert.h>
#include <sys/stat.h>

#include "base/lib/auth.h"
#include "base/lib/ll.host.h"
#include "base/lib/ll.bufsiz.h"
#include "base/lib/ll.syslog.h"
#include "base/lib/ll.hash.h"
#include "base/lib/ll.list.h"
#include "batch/lib/rpc.h"
#include "batch/mbd/mbd.h"

static int build_sbd_run_list(struct mbd_host *n,
                              struct wire_sbd_register *reg_ack)
{
    int count = 0;
    struct ll_list_entry *e;

    for (e = run_jobs_list.head; e != NULL; e = e->next) {
        struct job_data *job = (struct job_data *) e;
        int rank = job_sbd_rank(job, n);
        if (rank < 0)
            continue;
        if (job_every_host(job)) {
            /*
             * the host is still in run_hosts[], its rank, but its copy
             * finished and sbd dropped the job after the finish ack:
             * nothing of the job runs there anymore, not in the list
             * sent to its sbd
             */
            if (job->ranks[rank].end != RANK_END_NONE)
                continue;
        }
        count++;
    }

    LL_DEBUG("host=%s has count=%d number of jobs", n->net.name, count);
    if (count == 0)
        return 0;

    reg_ack->jobs = calloc(count, sizeof(struct wire_sbd_job));
    if (reg_ack->jobs == NULL) {
        LL_ERR("calloc failed count=%d", count);
        return -1;
    }

    time_t now = time(NULL);
    int i = 0;
    for (e = run_jobs_list.head; e != NULL; e = e->next) {
        struct job_data *job = (struct job_data *) e;
        int rank = job_sbd_rank(job, n);
        if (rank < 0)
            continue;
        pid_t pid = job->pid;
        if (job_every_host(job)) {
            /* done on this host, see above */
            if (job->ranks[rank].end != RANK_END_NONE)
                continue;
            pid = job->ranks[rank].pid;
            /*
             * the job is ending: TERM again, the one rank_kill() sent
             * may be lost. A rank with no pid yet gets it when its pid
             * arrives, see every_host_reply()
             */
            if (job->ending != END_NONE && pid != 0)
                reg_ack->jobs[i].sig = SIGTERM;
        }
        /* sbd syncs up on this list, restart the pid wait */
        if (pid == 0)
            job->pid_wait_time = now;
        reg_ack->jobs[i].job_id = job->job_id;
        reg_ack->jobs[i].pid = (int32_t) pid;
        i++;
    }

    reg_ack->num_jobs = i;

    return 0;
}

int mbd_sbd_register(XDR *xdrs, int32_t chan_id)
{
    struct wire_sbd_register reg;
    memset(&reg, 0, sizeof(reg));

    if (!xdr_wire_sbd_register(xdrs, &reg)) {
        LL_ERR("SBD_REGISTER decode failed");
        xdr_free((xdrproc_t) xdr_wire_sbd_register, &reg);
        chan_shutdown(chan_id);
        return -1;
    }

    char hostname[MAXHOSTNAMELEN];
    memcpy(hostname, reg.hostname, sizeof(hostname));
    hostname[sizeof(hostname) - 1] = 0;

    LL_DEBUG("enter host=%s", hostname);

    /* done with wire data */
    xdr_free((xdrproc_t) xdr_wire_sbd_register, &reg);

    struct mbd_host *host = ll_hash_search(&host_name_hash, hostname);
    if (host == NULL) {
        LL_ERRX("register from unknown host %s", hostname);
        chan_shutdown(chan_id);
        return -1;
    }

    if (host->sbd_chan != -1) {
        LL_ERRX("duplicate sbd registration from host=%s "
                "(already on chan=%d), rejecting",
                hostname, host->sbd_chan);
        chan_shutdown(chan_id);
        return -1;
    }
    host->sbd_chan = chan_id;
    char key[LL_BUFSIZ_32];
    snprintf(key, sizeof(key), "%d", chan_id);
    ll_hash_insert(&sbd_chan_hash, key, host, 0);

    struct wire_sbd_register reg_ack;
    memset(&reg_ack, 0, sizeof(reg_ack));
    if (build_sbd_run_list(host, &reg_ack) < 0) {
        LL_ERRX("host=%s build_sbd_run_list failed", host->net.name);
        mbd_sbd_disconnect(host);
        return -1;
    }

    /* a fresh sbd starts clean: HOST_TAINTED is cleared */
    host->state = HOST_OK | (host->state & HOST_CLOSED);
    host->taint_time = 0;
    LL_INFO("hostname=%s canon=%s addr=%s chan_fd=%d state=%d", hostname,
            host->net.name, host->net.addr, chan_id, host->state);

    struct protocol_header hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.operation = BATCH_SBD_REGISTER_ACK;
    hdr.status = MBD_OK;

    size_t siz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_sbd_register, &reg_ack);

    if (enqueue_signed(chan_id, &hdr, &reg_ack, siz,
                       (bool_t(*)(XDR *, void *)) xdr_wire_sbd_register) < 0) {
        LL_ERRX("failed enqueue ack sbd register to host=%s", host->net.name);
        xdr_free((xdrproc_t) xdr_wire_sbd_register, &reg_ack);
        mbd_sbd_disconnect(host);
        return -1;
    }

    xdr_free((xdrproc_t) xdr_wire_sbd_register, &reg_ack);
    return 0;
}

int32_t mbd_sbd_route(struct mbd_host *n)
{
    int chan_id = n->sbd_chan;

    if (chan_has_error(chan_id)) {
        LL_DEBUG("channel=%d sbd from=%s closed connection", chan_id,
                 chan_addr_str(chan_id));
        mbd_sbd_disconnect(n);
        return -1;
    }

    struct chan_buffer *buf;
    if (chan_dequeue(chan_id, &buf) < 0) {
        LL_ERR("chan_dequeue failed chan_id=%d", chan_id);
        chan_shutdown(chan_id);
        return -1;
    }

    struct protocol_header hdr;
    XDR xdrs;
    xdrmem_create(&xdrs, buf->data, buf->len, XDR_DECODE);
    if (!xdr_pack_hdr(&xdrs, &hdr)) {
        LL_ERR("xdr_pack_hdr failed chan_id=%d", chan_id);
        xdr_destroy(&xdrs);
        chan_free_buf(buf);
        chan_shutdown(chan_id);
        return -1;
    }

    /* validate opcode and version early */
    if (!valid_batch_op(hdr.operation)) {
        LL_ERR("invalid opcode=%d from=%s", hdr.operation,
               chan_addr_str(chan_id));
        xdr_destroy(&xdrs);
        chan_free_buf(buf);
        chan_shutdown(chan_id);
        return -1;
    }

    if (auth_verify_msg(buf->data, buf->len, AUTH_KEY_DAEMON) < 0) {
        LL_ERR("failed validate message opcode=%s from=%s",
               batch_op_str(hdr.operation), chan_addr_str(chan_id));
        xdr_destroy(&xdrs);
        chan_free_buf(buf);
        chan_shutdown(chan_id);
        return -1;
    }

    if (hdr.version != CURRENT_PROTOCOL_VERSION) {
        LL_ERR("unsupported version=0x%x from=%s", hdr.version,
               chan_addr_str(chan_id));
        xdr_destroy(&xdrs);
        chan_free_buf(buf);
        chan_shutdown(chan_id);
        return -1;
    }

    switch (hdr.operation) {
    case BATCH_NEW_JOB_REPLY:
        mbd_new_job_reply(n, &xdrs, &hdr);
        break;
    case BATCH_JOB_FINISH:
        mbd_job_finish(n, &xdrs);
        break;
    case BATCH_SBD_JOB_SIGNAL_REPLY:
        mbd_job_signal_reply(n, &xdrs, &hdr);
        break;
    case BATCH_JOB_MISSING:
        mbd_job_missing(n, &xdrs);
        break;
    }

    xdr_destroy(&xdrs);
    chan_free_buf(buf);

    return 0;
}

int mbd_sbd_disconnect(struct mbd_host *n)
{
    int chan_id = n->sbd_chan;

    LL_INFO("closing connection with on chan=%d host=%s addr=%s", chan_id,
            n->net.name, n->net.addr);

    n->sbd_chan = -1;
    /* HOST_TAINTED is cleared, the host is unavail anyway */
    n->state = HOST_UNAVAIL | (n->state & HOST_CLOSED);
    n->taint_time = 0;

    char key[LL_BUFSIZ_32];
    snprintf(key, sizeof(key), "%d", chan_id);
    ll_hash_remove(&sbd_chan_hash, key);
    chan_shutdown(chan_id);

    return 0;
}

static int read_sidecar(const struct job_data *job, struct wire_job_start *ws)
{
    char path[PATH_MAX];
    int n;

    n = snprintf(path, sizeof(path), "%s/%ld/%ld/submit", jobs_dir,
                 (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(path))
        return -1;

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        LL_ERR("fopen=%s failed", path);
        return -1;
    }

    char line[PATH_MAX + 16];
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = 0;

        if (strncmp(line, "IN_FILE=", 8) == 0) {
            ll_strlcpy(ws->in_file, line + 8, sizeof(ws->in_file));
            continue;
        }
        if (strncmp(line, "OUT_FILE=", 9) == 0) {
            ll_strlcpy(ws->out_file, line + 9, sizeof(ws->out_file));
            continue;
        }
        if (strncmp(line, "ERR_FILE=", 9) == 0) {
            ll_strlcpy(ws->err_file, line + 9, sizeof(ws->err_file));
            continue;
        }
        if (strncmp(line, "HOME_DIR=", 9) == 0) {
            ll_strlcpy(ws->home_dir, line + 9, sizeof(ws->home_dir));
            continue;
        }
        if (strncmp(line, "UMASK=", 6) == 0) {
            int u;
            ll_atoi(line + 6, &u);
            ws->umask = (uint32_t) u;
            continue;
        }
        if (strncmp(line, "CWD=", 4) == 0) {
            ll_strlcpy(ws->cwd, line + 4, sizeof(ws->cwd));
            continue;
        }
        if (strncmp(line, "COMMAND=", 8) == 0) {
            ll_strlcpy(ws->command, line + 8, sizeof(ws->command));
            continue;
        }
    }

    fclose(fp);
    return 0;
}

/*
 * Read the job script into ws->script.
 * Caller must free ws->script.data on success.
 * Returns 0 on success, -1 on error.
 */
static int read_script(const struct job_data *job,
                       struct wire_job_script *script)
{
    char path[PATH_MAX];
    int n;

    n = snprintf(path, sizeof(path), "%s/%ld/%ld/script.sh", jobs_dir,
                 (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(path))
        return -1;

    struct stat st;
    if (stat(path, &st) < 0) {
        LL_ERR("stat=%s failed", path);
        return -1;
    }

    if (st.st_size == 0) {
        LL_ERRX("job=%ld script is empty", job->job_id);
        return -1;
    }

    script->data = malloc((size_t) st.st_size + 1);
    if (script->data == NULL) {
        LL_ERR("malloc failed size=%ld", st.st_size);
        return -1;
    }

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        LL_ERR("fopen=%s failed", path);
        free(script->data);
        script->data = NULL;
        return -1;
    }

    size_t nr = fread(script->data, 1, (size_t) st.st_size, fp);
    fclose(fp);

    if (nr != (size_t) st.st_size) {
        LL_ERR("job=%ld script read short %zu/%ld", job->job_id, nr,
               st.st_size);
        free(script->data);
        script->data = NULL;
        return -1;
    }

    script->data[nr] = 0;
    script->len = (uint32_t) nr;

    return 0;
}

/*
 * Build the hosts string "host:cpus,host:cpus" from the sched plan.
 */
static void build_hosts_str(const struct job_data *job, char *buf,
                            size_t bufsiz)
{
    buf[0] = 0;
    for (int i = 0; i < job->run_nhosts; i++) {
        char entry[MAXHOSTNAMELEN + 16];
        snprintf(entry, sizeof(entry), "%s%s:%d", i > 0 ? "," : "",
                 job->run_hosts[i]->net.name, job->res.num_cpus);
        ll_strlcat(buf, entry, bufsiz);
    }
}

static void build_gpu_assigned_str(struct mbd_gpu *g, int num_gpus, char *buf,
                                   size_t bufsz)
{
    int assigned = 0;
    int i;

    buf[0] = 0;
    assert(g->count >= num_gpus);

    for (i = 0; i < g->count; i++) {
        if (g->ids[i].in_use)
            continue;
        /* Mark in use when building the sbd data buffer.
         * The ids must not be updated again in host_update_resource
         */
        g->ids[i].in_use = 1;
        if (assigned > 0)
            ll_strlcat(buf, ",", bufsz);
        char entry[16];
        snprintf(entry, sizeof(entry), "%d", g->ids[i].id);
        ll_strlcat(buf, entry, bufsz);
        assigned++;
        if (assigned == num_gpus)
            break;
    }
}

int mbd_dispatch_job(struct job_data *job)
{
    LL_DEBUG("enter job=%ld", job->job_id);
    struct mbd_host *h = job->run_hosts[0];

    assert(h->sbd_chan > 0);
    if (h->sbd_chan < 0) {
        LL_ERRX("job=%ld exec_host=%s sbd not connected", job->job_id,
                h->net.name);
        return -1;
    }

    /* a job on every host goes to every host, all or nothing: every
     * sbd must be there. The plan picks connected hosts only, see
     * mark_candidates().
     */
    int every = job_every_host(job);
    int nsend = 1;
    if (every) {
        nsend = job->run_nhosts;
        for (int i = 0; i < nsend; i++) {
            if (job->run_hosts[i]->sbd_chan < 0) {
                LL_ERRX("job=%ld host=%s sbd not connected", job->job_id,
                        job->run_hosts[i]->net.name);
                return -1;
            }
        }
    }
    /* every dispatch starts its ranks from nothing, a job of one host
     * uses rank 0
     */
    job_ranks_reset(job);

    struct wire_job_start ws;
    memset(&ws, 0, sizeof(ws));

    /* read file redirections from sidecar */
    if (read_sidecar(job, &ws) < 0) {
        LL_ERRX("job=%ld read_sidecar failed", job->job_id);
        abort();
        return -1;
    }

    /* read script from disk into ws.script */
    if (read_script(job, &ws.script) < 0) {
        LL_ERRX("job=%ld read_script failed", job->job_id);
        abort();
        return -1;
    }

    /* fill wire_job_start from job_data and sched_plan */
    ws.job_id = job->job_id;
    ws.flags = job->flags;
    ws.uid = job->uid;
    ws.gid = job->gid;
    ws.term_time = (int64_t) job->term_time;
    ws.gpus_per_host = job->res.num_gpus;
    ws.ncpus = job->res.num_cpus;
    ws.mem_mb = job->res.mem_mb;

    if (job->svc_inst != NULL) {
        /* the external port is picked by sbd and comes back
         * in BATCH_NEW_JOB_REPLY
         */
        ws.app_port = job->svc_inst->svc->port;
        ll_strlcpy(ws.token_env, job->svc_inst->svc->token_env,
                   sizeof(ws.token_env));
        ll_strlcpy(ws.token, job->svc_inst->token, sizeof(ws.token));
    }

    ll_strlcpy(ws.job_name, job->name, sizeof(ws.job_name));
    ll_strlcpy(ws.queue, job->queue->name, sizeof(ws.queue));
    ll_strlcpy(ws.username, job->user, sizeof(ws.username));
    ll_strlcpy(ws.gpu_model, job->res.gpu_model, sizeof(ws.gpu_model));

    build_hosts_str(job, ws.hosts, sizeof(ws.hosts));

    if (job->res.num_gpus > 0 && !every) {
        struct mbd_gpu *g = &h->res.gpu;
        build_gpu_assigned_str(g, job->res.num_gpus, ws.gpu_assigned,
                               sizeof(ws.gpu_assigned));
        ll_strlcpy(job->gpu_assigned, ws.gpu_assigned,
                   sizeof(job->gpu_assigned));
        /* the job holds num_gpus on every host, as reset_host_resources()
         * frees and the replay charges them. Which ids it uses there
         * only its own processes know, gpu_assigned names the first
         * host's
         */
        for (int i = 1; i < job->run_nhosts; i++)
            gpu_ids_mark_inuse(&job->run_hosts[i]->res.gpu,
                               job->res.num_gpus);
    }

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_NEW_JOB;
    hdr.status = MBD_OK;

    /* one message per host for a job on every host, each with its rank
     * and the gpu ids assigned on that host. gpu_assigned of the job
     * names the first host's
     */
    for (int i = 0; i < nsend; i++) {
        struct mbd_host *rh = job->run_hosts[i];

        ws.host_rank = i;
        if (job->res.num_gpus > 0 && every) {
            build_gpu_assigned_str(&rh->res.gpu, job->res.num_gpus,
                                   ws.gpu_assigned, sizeof(ws.gpu_assigned));
            if (i == 0)
                ll_strlcpy(job->gpu_assigned, ws.gpu_assigned,
                           sizeof(job->gpu_assigned));
        }

        /* buffer size: fixed struct + script payload + XDR overhead */
        size_t bufsz = PACKET_HEADER_SIZE
            + xdr_sizeof((xdrproc_t)xdr_wire_job_start, &ws);

        if (enqueue_signed(rh->sbd_chan, &hdr, &ws, bufsz,
                           (bool_t(*)(XDR *, void *)) xdr_wire_job_start) < 0) {
            LL_ERRX("job=%ld host=%s enqueue_payload failed", job->job_id,
                    rh->net.name);
            /* nothing sent yet, the job stays pending */
            if (i == 0) {
                free(ws.script.data);
                return -1;
            }
            /* the others got it: this host never sends its pid, the
             * pid timeout drops its sbd, which then reports the job
             * missing, see every_host_missing()
             */
            continue;
        }

        LL_INFO("job=%ld rank=%d enqueued to host=%s", job->job_id, i,
                rh->net.name);
    }

    free(ws.script.data);

    job->dispatch_time = time(NULL);
    job->pid_wait_time = job->dispatch_time;
    job->state = JOB_RUNNING;

    event_job_start(job);

    job_move_list(job, &pend_jobs_list, &run_jobs_list, JOB_LIST_RUN);

    LL_INFO("job=%ld flags=0x%x dispatched to host=%s", job->job_id,
            job->flags, h->net.name);

    return 0;
}

/* sbd doesn't recognize this job -- probably sbd restarted while
 * processing job start, so it has no record of the dispatch. Put
 * the job back to pend and let it be redispatched.
 */
void mbd_job_missing(struct mbd_host *n, XDR *xdrs)
{
    struct wire_job_state s;

    memset(&s, 0, sizeof(s));
    if (!xdr_wire_job_state(xdrs, &s)) {
        LL_ERR("xdr_wire_job_state decode failed from=%s",
               chan_addr_str(n->sbd_chan));
        return;
    }

    LL_DEBUG("enter job=%ld", s.job_id);

    struct job_data *job = job_find(s.job_id);
    if (job == NULL) {
        LL_ERRX("cannot find job=%ld", s.job_id);
        return;
    }

    /* frozen, see replay_mark_orphans() */
    if (job->list_id == JOB_LIST_ORPHAN) {
        LL_ERRX("job=%ld is orphan, missing report from sbd=%s ignored",
                job->job_id, n->net.name);
        return;
    }
    if (job_sbd_rank(job, n) < 0) {
        LL_ERRX("job=%ld missing report from wrong host=%s", s.job_id,
                n->net.name);
        return;
    }

    /* a job on every host lost on one host, see everyhost.c */
    if (job_every_host(job)) {
        every_host_missing(job, n);
        return;
    }

    if (job->state != JOB_RUNNING && job->state != JOB_SUSPENDED) {
        LL_ERRX("job=%ld state=%s cannot be marked missing", job->job_id,
                job_state_str(job->state));
        return;
    }

    /* the job on its one host, rank 0, is lost */
    job_rank_done(job, 0, RANK_END_LOST, 0, NULL);

    // Free host resources
    reset_host_resources(job);
    token_pool_release(job);

    // Update the queue counters before resetting the job state
    if (job->state == JOB_RUNNING)
        job->queue->num_run--;

    if (job->state == JOB_SUSPENDED)
        job->queue->num_susp--;

    // sbd has no record of this dispatch (see mbd_job_reject_dispatch,
    // which this mirrors) -- clear it so a stale dispatch_time/fork_time
    // doesn't survive into a later finish_jobs_list compaction.
    job->pid = 0;
    job->fork_time = 0;
    job->dispatch_time = 0;
    job->pid_wait_time = 0;
    job->pend_reason = PEND_NONE;
    job->state = JOB_PENDING;
    job->queue->num_cpus_used -= job->res.num_cpus * job->run_nhosts;
    job->queue->num_hosts_used -= job->run_nhosts;
    job->queue->num_jobs--;

    job_move_list(job, &run_jobs_list, &pend_jobs_list, JOB_LIST_PEND);
    job->queue->num_jobs++;
    job->queue->num_pend++;

    mbd_assert_counters();
    event_job_pend(job);

    LL_INFO("job=%ld reported missing by sbd=%s forced pending", s.job_id,
            n->net.name);
}
