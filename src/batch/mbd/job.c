/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <syslog.h>
#include <assert.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>

#include "base/lib/auth.h"
#include "base/lib/ll.syslog.h"
#include "base/lib/ll.conf.h"
#include "base/lib/ll.list.h"
#include "base/lib/ll.hash.h"
#include "batch/mbd/mbd.h"
#include "batch/lib/wire.h"
#include "batch/lib/log.h"
#include "batch/lib/dependency.h"

struct ll_list pend_jobs_list;
struct ll_list run_jobs_list;
struct ll_list finish_jobs_list;
struct ll_list orphan_jobs_list;

int64_t job_id_seq = 0;
struct ll_hash job_id_hash;
int assert_counters = 0;

static int64_t next_job_id(void)
{
    do {
        job_id_seq++;
    } while (job_find(job_id_seq) != NULL);

    return job_id_seq;
}

void job_free(struct job_data *job)
{
    dep_list_free(&job->deps);
    free(job->run_hosts);
    job_ranks_free(job);
    ll_hash_clear(&job->res.machines, NULL);
    ll_list_clear(&job->res.tokens, free);
    if (job_is_service(job)) {
        struct service_instance *inst = job->svc_inst;
        ll_list_remove(&inst->svc->instances, &inst->ent);
        free(inst);
    }

    free(job);
}

/* a job asking for more CPUs than the queue's USER_MAX_CPUS could
 * never run there */
static int queue_cpus_fit(const struct mbd_queue *q, const struct job_data *job)
{
    if (q->user_max_cpus < 0)
        return 1;

    int want = job->res.num_cpus * job->res.num_hosts;
    if (want > q->user_max_cpus) {
        LL_ERRX("job=%ld user=%s asks for cpus=%d, queue=%s "
                "user_max_cpus=%d",
                job->job_id, job->user, want, q->name, q->user_max_cpus);
        return 0;
    }
    return 1;
}

static int queue_user_allowed(const struct mbd_queue *q, const char *user)
{
    // 0 means all... sigh
    if (q->user_hash.nentries == 0)
        return 1;

    if (ll_hash_contains(&q->user_hash, user) > 0)
        return 1;

    return 0;
}

static struct job_data *job_alloc(struct wire_job_submit *ws, int *err)
{
    struct job_data *job = calloc(1, sizeof(struct job_data));
    if (job == NULL) {
        LL_ERR("calloc failed");
        *err = ENOMEM;
        return NULL;
    }

    job->job_id = next_job_id();
    job->priority = 0;
    job->flags = ws->flags;
    job->state = JOB_PENDING;
    if (job->flags & JOB_FLAG_HOLD)
        job->state = JOB_HELD;
    job->submit_time = time(NULL);
    ll_strlcpy(job->user, ws->username, sizeof(job->user));
    job->begin_time = (time_t) ws->begin_time;
    job->term_time = (time_t) ws->term_time;
    ll_strlcpy(job->project, ws->project, sizeof(job->project));

    if (ws->run_limit < 0) {
        LL_ERRX("job=%ld invalid run_limit=%d", job->job_id, ws->run_limit);
        free(job);
        *err = EINVAL;
        return NULL;
    }
    job->run_limit = ws->run_limit;

    ll_strlcpy(job->res.gpu_model, ws->gpu_model, sizeof(job->res.gpu_model));
    job->res.num_cpus = ws->num_cpus;
    job->res.num_hosts = ws->num_hosts;
    job->res.num_gpus = ws->num_gpus;
    job->res.mem_mb = ws->mem_mb;
    job->res.storage_mb = ws->storage_mb;

    // Expand the host group and set the num_hosts
    int nlisted = machines_hash_populate(&job->res.machines, ws->machines);
    if (nlisted != (int) job->res.machines.nentries) {
        LL_ERRX("job=%ld machines=%s lists a host twice", job->job_id,
                ws->machines);
        ll_hash_clear(&job->res.machines, NULL);
        free(job);
        *err = EINVAL;
        return NULL;
    }
    if (job->res.machines.nentries > 0)
        job->res.num_hosts = job->res.machines.nentries;

    ll_strlcpy(job->res.machines_str, ws->machines,
               sizeof(job->res.machines_str));

    if (ws->name[0] == 0) {
        ll_strlcpy(job->name, "-", sizeof(job->name));
        ll_strlcpy(ws->name, "-", sizeof(ws->name));
    } else {
        ll_strlcpy(job->name, ws->name, sizeof(job->name));
    }

    char *queue;
    if (ws->queue[0] == 0) {
        queue = ll_params[LL_DEFAULT_QUEUE].val;
        ll_strlcpy(ws->queue, queue, sizeof(ws->queue));
    } else {
        queue = ws->queue;
    }

    job->queue = ll_hash_search(&queue_name_hash, queue);
    if (job->queue == NULL) {
        LL_ERRX("queue='%s' not found", queue);
        free(job);
        *err = EINVAL;
        return NULL;
    }
    job->priority = job->queue->priority;

    if (!queue_user_allowed(job->queue, job->user)) {
        LL_ERRX("job=%ld user=%s not allowed in queue=%s", job->job_id,
                job->user, job->queue->name);
        free(job);
        *err = EPERM;
        return NULL;
    }

    if (job->res.num_hosts < 1) {
        LL_ERRX("job=%ld invalid num_host=%d forcing to one 1", job->job_id,
                job->res.num_hosts);
        job->res.num_hosts = 1;
    }

    /* larger than USER_MAX_CPUS on its own: it would never run */
    if (!queue_cpus_fit(job->queue, job)) {
        free(job);
        *err = EINVAL;
        return NULL;
    }

    job->run_hosts = calloc(job->res.num_hosts, sizeof(struct mbd_host *));
    if (job->run_hosts == NULL) {
        LL_ERR("job=%ld calloc run_hosts failed", job->job_id);
        free(job);
        *err = ENOMEM;
        return NULL;
    }
    if (job_ranks_alloc(job) < 0) {
        free(job->run_hosts);
        free(job);
        *err = ENOMEM;
        return NULL;
    }
    return job;
}

/* insert a host, or the members of a group, return how many names */
static int machines_hash_insert_token(struct ll_hash *h, const char *tok)
{
    struct mbd_group *g = ll_hash_search(&group_name_hash, tok);
    if (g) {
        char tmp[LL_BUFSIZ_1K];
        char *save;
        int n = 0;
        ll_strlcpy(tmp, g->members, sizeof(tmp));
        char *m = strtok_r(tmp, " \t", &save);
        while (m) {
            ll_hash_insert(h, m, NULL, 0);
            n++;
            m = strtok_r(NULL, " \t", &save);
        }
        return n;
    }
    ll_hash_insert(h, tok, NULL, 0);
    return 1;
}

/* the hosts of --machines, groups expanded. Returns how many names were
 * listed: more than h->nentries, a host is there twice */
int machines_hash_populate(struct ll_hash *h, const char *machines)
{
    char buf[LL_BUFSIZ_4K];
    char *save;
    int n = 0;

    ll_hash_init(h, 101);
    if (machines[0] == 0)
        return 0;

    ll_strlcpy(buf, machines, sizeof(buf));
    char *tok = strtok_r(buf, " \t,", &save);
    while (tok) {
        n += machines_hash_insert_token(h, tok);
        tok = strtok_r(NULL, " \t,", &save);
    }
    return n;
}

static int write_script(const struct job_data *job,
                        const struct wire_job_script *script)
{
    char dir[PATH_MAX];
    int n = snprintf(dir, sizeof(dir), "%s/%ld/%ld", jobs_dir,
                     (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(dir))
        return -1;

    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        int e = errno;
        LL_ERR("mkdir=%s", dir);
        errno = e;
        return -1;
    }

    char path[PATH_MAX];
    n = snprintf(path, sizeof(path), "%s/%ld/%ld/script.sh", jobs_dir,
                 (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(path))
        return -1;

    char tmp[PATH_MAX];
    n = snprintf(tmp, sizeof(tmp), "%s/%ld/%ld/script.sh.tmp", jobs_dir,
                 (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(tmp))
        return -1;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    if (fd < 0) {
        int e = errno;
        LL_ERR("open %s", tmp);
        errno = e;
        return -1;
    }

    ssize_t nw = write(fd, script->data, script->len);
    if (nw < 0 || (uint32_t) nw != script->len) {
        int e = errno;
        LL_ERR("write %s", tmp);
        close(fd);
        errno = e;
        return -1;
    }

    if (fsync(fd) < 0) {
        int e = errno;
        LL_ERR("fsync %s", tmp);
        close(fd);
        errno = e;
        return -1;
    }
    close(fd);

    if (rename(tmp, path) < 0) {
        int e = errno;
        LL_ERR("rename %s -> %s", tmp, path);
        errno = e;
        return -1;
    }

    return 0;
}

static int write_sidecar(const struct job_data *job,
                         const struct wire_job_submit *ws)
{
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%ld/%ld/submit", jobs_dir,
                     (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(path))
        return -1;

    char tmp[PATH_MAX];
    n = snprintf(tmp, sizeof(tmp), "%s/%ld/%ld/submit.tmp", jobs_dir,
                 (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(tmp))
        return -1;

    FILE *fp = fopen(tmp, "w");
    if (fp == NULL) {
        int e = errno;
        LL_ERR("fopen %s: %m", tmp);
        errno = e;
        return -1;
    }

    fprintf(fp, "JOB_ID=%ld\n", job->job_id);
    fprintf(fp, "UID=%u\n", job->uid);
    fprintf(fp, "GID=%u\n", job->gid);
    fprintf(fp, "USERNAME=%s\n", ws->username);
    fprintf(fp, "NAME=%s\n", ws->name);
    fprintf(fp, "QUEUE=%s\n", ws->queue);
    fprintf(fp, "PROJECT=%s\n", ws->project);
    fprintf(fp, "SUBMIT_HOST=%s\n", ws->submit_host);
    fprintf(fp, "HOME_DIR=%s\n", ws->home_dir);
    fprintf(fp, "CWD=%s\n", ws->cwd);
    fprintf(fp, "COMMAND=%s\n", ws->command);
    fprintf(fp, "IN_FILE=%s\n", ws->in_file);
    fprintf(fp, "OUT_FILE=%s\n", ws->out_file);
    fprintf(fp, "ERR_FILE=%s\n", ws->err_file);
    fprintf(fp, "NUM_CPUS=%d\n", ws->num_cpus);
    fprintf(fp, "NUM_NHOSTS=%d\n", ws->num_hosts);
    fprintf(fp, "NUM_GPUS=%d\n", ws->num_gpus);
    fprintf(fp, "MEM_MB=%lu\n", ws->mem_mb);
    fprintf(fp, "UMASK=%o\n", ws->umask);
    fprintf(fp, "FLAGS=%u\n", ws->flags);
    fprintf(fp, "BEGIN_TIME=%ld\n", ws->begin_time);
    fprintf(fp, "TERM_TIME=%ld\n", ws->term_time);
    fprintf(fp, "DEPEND_COND=%s\n", ws->depend_cond);
    fprintf(fp, "MACHINES=%s\n", ws->machines);
    fprintf(fp, "GPU_MODEL=%s\n", ws->gpu_model);
    fprintf(fp, "COMMENT=%s\n", ws->comment);
    fprintf(fp, "TOKENPOOL=%s\n", ws->tokenpool);

    if (fflush(fp) != 0 || ferror(fp)) {
        int e = errno;
        LL_ERR("write error %s: %m", tmp);
        fclose(fp);
        errno = e;
        return -1;
    }
    fclose(fp);

    if (rename(tmp, path) < 0) {
        int e = errno;
        LL_ERR("rename %s -> %s: %m", tmp, path);
        errno = e;
        return -1;
    }

    if (chmod(path, 0644) < 0) {
        int e = errno;
        LL_ERR("job=%ld chmod=%s to 644 failed", job->job_id, path);
        errno = e;
        return -1;
    }

    return 0;
}

static int job_uses_host(struct job_data *job, struct mbd_host *h)
{
    for (int i = 0; i < job->run_nhosts; i++) {
        if (job->run_hosts[i] == h)
            return 1;
    }

    return 0;
}

/* Parse "pool=count,..." into job->res.tokens. Submit checks the pools
 * exist, replay does not: a pool missing from the config is kept by
 * name and the job becomes an orphan, see job_is_orphan().
 */
int job_parse_tokens(struct job_data *job, const char *tokenpool,
                     int check_pool)
{
    if (tokenpool[0] == 0)
        return 0;

    char buf[LL_BUFSIZ_1K];
    ll_strlcpy(buf, tokenpool, sizeof(buf));

    char *tok = strtok(buf, ",");
    while (tok != NULL) {
        char *eq = strchr(tok, '=');
        if (eq == NULL) {
            LL_ERRX("job=%ld invalid token spec=%s", job->job_id, tok);
            errno = EINVAL;
            return -1;
        }
        *eq = 0;
        int count;
        if (ll_atoi(eq + 1, &count) < 0 || count <= 0) {
            LL_ERRX("job=%ld invalid token count=%s", job->job_id, eq + 1);
            errno = EINVAL;
            return -1;
        }
        if (check_pool && ll_hash_search(&token_pool_name_hash, tok) == NULL) {
            LL_ERRX("job=%ld token pool=%s not found", job->job_id, tok);
            errno = EINVAL;
            return -1;
        }
        struct job_token *t = calloc(1, sizeof(*t));
        if (t == NULL) {
            LL_ERR("calloc job_token failed");
            return -1;
        }
        ll_strlcpy(t->name, tok, sizeof(t->name));
        t->count = count;
        ll_list_append(&job->res.tokens, &t->ent);
        tok = strtok(NULL, ",");
    }
    return 0;
}

static int job_write_usage(const struct job_data *job,
                           const struct wire_job_finish *s)
{
    char dir[PATH_MAX + LL_BUFSIZ_32];
    int n = snprintf(dir, sizeof(dir), "%s/%ld/%ld", jobs_dir,
                     (job->job_id % JOB_BUCKETS), job->job_id);
    if (n < 0 || n >= (int) sizeof(dir))
        return -1;

    char path[PATH_MAX + LL_BUFSIZ_64];
    snprintf(path, sizeof(path), "%s/usage", dir);

    FILE *f = fopen(path, "w");
    if (f == NULL) {
        LL_ERR("job=%ld open usage failed: %m", job->job_id);
        return -1;
    }
    fprintf(f, "pid=%d\n", s->pid);
    fprintf(f, "mem_mb=%lu\n", s->mem_mb);
    fprintf(f, "swap_mb=%lu\n", s->swap_mb);
    fprintf(f, "cpu_time=%.2f\n", s->cpu_time);
    fclose(f);

    LL_INFO("job=%ld usage written", job->job_id);
    return 0;
}

/* sbd rejects only before fork, on its own failures: job dir, state
 * dir, script, namespace, fork. Taint the host so the next dispatch
 * goes elsewhere, see mark_candidates().
 */
void host_taint(struct mbd_host *h, int64_t job_id)
{
    h->state |= HOST_TAINTED;
    h->taint_time = time(NULL);
    LL_INFO("host=%s tainted for %d secs by job=%ld reject", h->net.name,
            TAINT_TIME, job_id);
}

/* Undo the dispatch: release what the job held and put it back on the
 * pending list. A rejected job, or a job on every host once all its
 * hosts are done after a reject or a lost job, see every_host_done().
 */
void job_requeue(struct job_data *job)
{
    LL_DEBUG("enter job=%ld", job->job_id);
    assert(job->state == JOB_RUNNING || job->state == JOB_SUSPENDED);
    assert(job->list_id == JOB_LIST_RUN);

    reset_host_resources(job);
    token_pool_release(job);

    if (job->state == JOB_RUNNING)
        job->queue->num_run--;
    else
        job->queue->num_susp--;

    job->queue->num_pend++;
    job->queue->num_cpus_used -= job->res.num_cpus * job->run_nhosts;
    job->queue->num_hosts_used -= job->run_nhosts;

    job->pid = 0;
    job->fork_time = 0;
    job->dispatch_time = 0;
    job->pid_wait_time = 0;
    job->state = JOB_PENDING;
    job->pend_reason = PEND_NONE;
    /* told to end was for that run */
    job->flags &= ~JOB_FLAG_TOLD_TO_END;

    memset(job->run_hosts, 0, job->res.num_hosts * sizeof(job->run_hosts[0]));
    job->run_nhosts = 0;

    job_move_list(job, &run_jobs_list, &pend_jobs_list, JOB_LIST_PEND);

    LL_INFO("job=%ld back to pending", job->job_id);

    mbd_assert_counters();

    event_job_pend(job);
}

/* ack a BATCH_NEW_JOB_REPLY, a pid or a reject: sbd stops resending */
void job_reply_ack(struct mbd_host *host, int64_t job_id)
{
    struct wire_job_ack ack;
    memset(&ack, 0, sizeof(ack));
    ack.job_id = job_id;
    ack.ack_op = BATCH_NEW_JOB_REPLY;

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_NEW_JOB_REPLY_ACK;
    hdr.status = MBD_OK;

    if (enqueue_signed(host->sbd_chan, &hdr, &ack, LL_BUFSIZ_1K,
                       (bool_t(*)(XDR *, void *)) xdr_wire_job_ack) < 0) {
        LL_ERR("job=%ld enqueue_payload failed", job_id);
        return;
    }
}

// Undo the optimistic dispatch to sbd. Running jobs got back to pending.
static void mbd_job_reject_dispatch(struct job_data *job)
{
    LL_DEBUG("enter job=%ld", job->job_id);
    assert(job->state == JOB_RUNNING);
    assert(job->list_id == JOB_LIST_RUN);

    struct mbd_host *h = job->run_hosts[0];
    int sbd_chan = h->sbd_chan;

    LL_ERRX("job=%ld rejected by sbd=%s, returning to pending", job->job_id,
           chan_addr_str(sbd_chan));

    host_taint(h, job->job_id);
    job_rank_done(job, 0, RANK_END_REJECT, 0, NULL);
    job_requeue(job);

    LL_INFO("job=%ld returned to pending after sbd reject from=%s",
            job->job_id, chan_addr_str(sbd_chan));

    job_reply_ack(h, job->job_id);
}

void reset_host_resources(struct job_data *job)
{
    LL_DEBUG("enter job=%ld", job->job_id);
    for (int i = 0; i < job->run_nhosts; i++) {
        struct mbd_host *h = job->run_hosts[i];

        /* only an orphan runs on a stale host, nothing was charged */
        if (h->stale)
            continue;

        h->res.free_cpu += job->res.num_cpus;
        h->res.free_mem_mb += (int64_t) job->res.mem_mb;
        h->res.free_storage_mb += (int64_t) job->res.storage_mb;
        h->num_jobs--;
        h->num_cpus_used -= job->res.num_cpus;

        if (job->state == JOB_RUNNING)
            h->num_run--;

        if (job->state == JOB_SUSPENDED)
            h->num_susp--;

        if (job->flags & JOB_FLAG_EXCLUSIVE)
            h->exclusive = 0;

        if (job->res.num_gpus > 0) {
            gpu_ids_mark_free(&h->res.gpu, job->res.num_gpus);
        }

        LL_DEBUG("host=%s free_cpu=%d free_mem_mb=%ld free_storage_mb=%ld "
                 "free_gpu=%d num_jobs=%d",
                 h->net.name, h->res.free_cpu, h->res.free_mem_mb,
                 h->res.free_storage_mb, gpu_ids_count_free(&h->res.gpu),
                 h->num_jobs);
    }
}

/* The rank of host n in the job, the index in run_hosts[], if the sbd
 * of n runs the job, else -1. A job on every host runs on all its
 * hosts, any other job on its first host only.
 */
int job_sbd_rank(const struct job_data *job, const struct mbd_host *n)
{
    if (job->run_nhosts <= 0)
        return -1;

    if (!job_every_host(job)) {
        if (job->run_hosts[0] == n)
            return 0;
        return -1;
    }

    for (int i = 0; i < job->run_nhosts; i++) {
        if (job->run_hosts[i] == n)
            return i;
    }

    return -1;
}

/* 1 if the sbd of every host running the job is connected. A host of
 * a job on every host that is done does not count. */
int job_hosts_connected(const struct job_data *job)
{
    if (!job_every_host(job)) {
        if (job->run_hosts[0]->sbd_chan < 0)
            return 0;
        return 1;
    }

    for (int i = 0; i < job->run_nhosts; i++) {
        if (job->ranks[i].end != RANK_END_NONE)
            continue;
        if (job->run_hosts[i]->sbd_chan < 0)
            return 0;
    }

    return 1;
}

static int dep_resolve_job(int64_t job_id, void *ctx)
{
    char key[LL_BUFSIZ_32];

    (void) ctx;
    snprintf(key, sizeof(key), "%ld", job_id);
    if (ll_hash_search(&job_id_hash, key))
        return 1;

    return 0;
}

static int job_deps_set(struct job_data *job, const char *depend_cond,
                        dep_resolve_fn resolve)
{
    if (depend_cond[0] == 0)
        return 0;

    ll_strlcpy(job->depend_cond, depend_cond, sizeof(job->depend_cond));

    if (dep_parse(depend_cond, &job->deps, resolve, NULL) != 0)
        return -1;

    return 0;
}

static int job_parse_deps(struct job_data *job, const char *depend_cond)
{
    if (job_deps_set(job, depend_cond, dep_resolve_job) < 0) {
        LL_ERRX("job=%ld invalid dependency expression=%s", job->job_id,
                depend_cond);
        errno = EINVAL;
        return -1;
    }

    return 0;
}

/*
 * job_replay_deps - rebuild job->deps and job->depend_cond from a
 * manifest record during replay.
 *
 * No existence check here (resolve == NULL): a referenced job_id may
 * not be loaded yet (records are replayed in log order) and that is
 * not an error. job_dep_satisfied() already treats a missing target
 * as unsatisfied, same as at runtime. A parse failure here means the
 * manifest itself is corrupt; log it and leave the job with no
 * dependency rather than aborting the whole replay over one record.
 */
void job_replay_deps(struct job_data *job, const char *depend_cond)
{
    if (job_deps_set(job, depend_cond, NULL) < 0) {
        LL_ERR("job=%ld corrupt dependency expression in manifest=%s",
               job->job_id, depend_cond);
        dep_list_free(&job->deps);
        job->depend_cond[0] = 0;
    }
}

static int job_register_reply(int chan_id, int64_t job_id)
{
    struct wire_job_submit_reply reply;
    memset(&reply, 0, sizeof(reply));
    reply.job_id = job_id;

    struct protocol_header rep_hdr;
    init_protocol_header(&rep_hdr);
    rep_hdr.operation = BATCH_JOB_SUBMIT_ACK;
    rep_hdr.status = MBD_OK;

    size_t siz = PACKET_HEADER_SIZE + sizeof(reply) + LL_BUFSIZ_64;

    if (enqueue_payload(chan_id, &rep_hdr, &reply, siz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_job_submit_reply) <
        0) {
        LL_ERR("enqueue_payload failed job=%ld", job_id);
        return -1;
    }

    return 0;
}

static void job_register_error(int chan_id, int status)
{
    struct wire_job_submit_reply reply;
    memset(&reply, 0, sizeof(reply));
    reply.job_id = -1;

    struct protocol_header rep_hdr;
    init_protocol_header(&rep_hdr);
    rep_hdr.operation = BATCH_JOB_SUBMIT_ACK;
    rep_hdr.status = status;

    size_t siz = PACKET_HEADER_SIZE + sizeof(reply) + LL_BUFSIZ_64;

    /* Best effort: ignore enqueue failure, caller closes the connection. */
    enqueue_payload(chan_id, &rep_hdr, &reply, siz,
                    (bool_t(*)(XDR *, void *)) xdr_wire_job_submit_reply);
}

struct job_data * job_prepare(struct wire_job_submit *ws,
                              const struct wire_job_script *script,
                              const struct protocol_header *hdr,
                              int *err)
{
    struct job_data *job;

    job = job_alloc(ws, err);
    if (job == NULL) {
        LL_ERRX("job_alloc for uid=%d failed", hdr->uid);
        return NULL;
    }

    job->uid = (uid_t) hdr->uid;
    job->gid = (gid_t) hdr->gid;

    if (write_script(job, script) < 0) {
        *err = errno;
        LL_ERR("write_script failed job=%ld", job->job_id);
        job_free(job);
        return NULL;
    }

    if (write_sidecar(job, ws) < 0) {
        *err = errno;
        LL_ERR("write_sidecar failed job=%ld", job->job_id);
        job_free(job);
        return NULL;
    }

    if (job_parse_tokens(job, ws->tokenpool, 1) < 0) {
        *err = errno;
        LL_ERRX("job=%ld invalid token pool spec", job->job_id);
        job_free(job);
        return NULL;
    }

    ll_strlcpy(job->res.tokenpool_str, ws->tokenpool,
               sizeof(job->res.tokenpool_str));

    if (job_parse_deps(job, ws->depend_cond) < 0) {
        *err = errno;
        LL_ERRX("job=%ld invalid dependency spec", job->job_id);
        job_free(job);
        return NULL;
    }

    return job;
}

void job_commit(struct job_data *job, struct wire_job_submit *ws)
{
    char key[LL_BUFSIZ_32];

    snprintf(key, sizeof(key), "%ld", job->job_id);

    enum ll_hash_status hs;
    hs = ll_hash_insert(&job_id_hash, key, job, 0);
    assert(hs == LL_HASH_INSERTED);

    job_deps_hold(job);

    job_set_list(job, &pend_jobs_list, JOB_LIST_PEND);

    event_job_new(job, ws);

    if (job->state == JOB_PENDING)
        job->queue->num_pend++;
    else if (job->state == JOB_HELD)
        job->queue->num_held++;

    job->queue->num_jobs++;

    LL_INFO("job=%ld flags=0x%x user=%s queue=%s num_jobs=%d num_pend=%d "
            "dependency=%s", job->job_id, job->flags, job->user,
            job->queue->name, job->queue->num_jobs, job->queue->num_pend,
            (job->depend_cond[0] != 0 ?job->depend_cond : "none"));
}

static void job_discard(struct job_data *job)
{
    /*
     * TODO: remove the per-job directory and files before freeing the job.
     */
    job_free(job);
}

static void job_discard_prepared(struct ll_list *prepared)
{
    struct ll_list_entry *e;
    struct ll_list_entry *next;

    for (e = prepared->head; e != NULL; e = next) {
        next = e->next;

        struct job_data *job = (struct job_data *) e;

        ll_list_remove(prepared, &job->ent);
        job_discard(job);
    }
}

static void job_commit_prepared(struct ll_list *prepared,
                                struct wire_job_submit *ws)
{
    while (prepared->head != NULL) {
        struct job_data *job;
        job = (struct job_data *) prepared->head;

        ll_list_remove(prepared, &job->ent);
        job_commit(job, ws);
    }
}

void job_register(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_job_submit ws;
    memset(&ws, 0, sizeof(ws));

    if (!xdr_wire_job_submit(xdrs, &ws)) {
        LL_ERRX("xdr_wire_job_submit failed");
        chan_shutdown(chan_id);
        return;
    }

    LL_DEBUG("enter uid=%u", hdr->uid);

    struct wire_job_script script;
    memset(&script, 0, sizeof(script));

    if (!xdr_wire_job_script(xdrs, &script)) {
        LL_ERRX("xdr_wire_job_script failed");
        chan_shutdown(chan_id);
        return;
    }

    /*
     * An ordinary job uses the default 0-0 range and therefore executes
     * this loop once. An array replaces the range with the user request.
     */
    int32_t start = 0;
    int32_t end = 0;
    int32_t stride = 1;

    if (ws.flags & JOB_FLAG_ARRAY) {
        if (ws.array_stride <= 0 || ws.array_end < ws.array_start) {
            LL_ERRX("invalid array range %d-%d:%d uid=%d", ws.array_start,
                    ws.array_end, ws.array_stride, hdr->uid);
            job_register_error(chan_id, EINVAL);
            free(script.data);
            return;
        }

        int32_t array_cnt =
            (ws.array_end - ws.array_start) / ws.array_stride + 1;
        if (array_cnt > max_array_cnt) {
            LL_ERRX("array size=%d exceeds LL_ARRAY_MAX_SIZE=%d uid=%d",
                    array_cnt, max_array_cnt, hdr->uid);
            job_register_error(chan_id, EINVAL);
            free(script.data);
            return;
        }

        start = ws.array_start;
        end = ws.array_end;
        stride = ws.array_stride;
    }

    struct ll_list prepared_jobs;
    ll_list_init(&prepared_jobs);

    int64_t array_id = 0;
    int64_t prev_id = 0;
    struct job_data *array_head = NULL;
    int err = 0;

    for (int32_t index = start; index <= end; index += stride) {
        struct job_data *job;

        job = job_prepare(&ws, &script, hdr, &err);
        if (job == NULL) {
            assert(err != 0);

            LL_ERRX("job preparation failed index=%d uid=%d user=%s err=%d",
                    index, hdr->uid, ws.username, err);

            job_discard_prepared(&prepared_jobs);
            free(script.data);
            job_register_error(chan_id, err);
            return;
        }

        if (array_id == 0) {
            array_id = job->job_id;
            array_head = job;
        } else {
            /* job_find_array() walks job_id one-by-one from the head,
             * so a gap here (next_job_id() skipped a used id) breaks
             * that lookup for every later element. */
            assert(job->job_id == prev_id + 1);
        }
        prev_id = job->job_id;

        if (ws.flags & JOB_FLAG_ARRAY) {
            job->array_id = array_id;
            job->array_index = index;
            job->array_start = start;
            job->array_end = end;
            job->array_stride = stride;
            array_head->array_element_cnt++;
        }

        /*
         * Prepared jobs remain private to this submission. They are not
         * visible through the global hash or pending list yet.
         */
        ll_list_append(&prepared_jobs, &job->ent);
    }

    free(script.data);

    /*
     * array_id is also the ordinary job ID when the loop executes once.
     * For arrays it is the first element's job ID and the common array ID.
     */
    if (job_register_reply(chan_id, array_id) < 0) {
        job_discard_prepared(&prepared_jobs);
        return;
    }

    job_commit_prepared(&prepared_jobs, &ws);
    job_id_seq_write(); /* sequence must never go backwards */
}

/*
 * job_set_list - append job to list and record which list it is on.
 * Always use this instead of bare ll_list_append for job lists.
 */
void job_set_list(struct job_data *job, struct ll_list *list,
                  enum job_list_id list_id)
{
    ll_list_append(list, &job->ent);
    job->list_id = list_id;
}

/*
 * job_move_list - move job from one list to another atomically.
 * Always use this instead of bare ll_list_remove + ll_list_append.
 */
void job_move_list(struct job_data *job, struct ll_list *from,
                   struct ll_list *to, enum job_list_id list_id)
{
    ll_list_remove(from, &job->ent);
    ll_list_append(to, &job->ent);
    job->list_id = list_id;
}

/*
 * job_array_element_finished - call explicitly from every code path
 * that moves an array element into finish_jobs_list (live finish,
 * killed-while-pending, and replay). No-op for ordinary jobs. Head
 * stays retained in events_rebuild() until this reaches 0.
 */
void job_array_element_finished(struct job_data *job)
{
    if (job->array_id == 0)
        return;

    struct job_data *head = job_find(job->array_id);
    if (head != NULL)
        head->array_element_cnt--;
}

struct job_data *job_find(int64_t job_id)
{
    char buf[LL_BUFSIZ_32];
    sprintf(buf, "%ld", job_id);
    return ll_hash_search(&job_id_hash, buf);
}

/*
 * Find one array element by (array_id, array_index). The head
 * (job_id == array_id) is always retained in job_id_hash while any
 * element is outstanding (see events_rebuild()), and element job_ids
 * are contiguous from the head by construction (see the assert in
 * job_register()'s array loop) -- so the element is resolved directly
 * as job_find(array_id + offset) rather than scanning every job on
 * every list.
 */
struct job_data *job_find_array(int64_t array_id, int32_t array_index)
{
    struct job_data *head = job_find(array_id);
    /* head->array_id == head->job_id only for the actual head -- any
     * other array element carries a nonzero array_id too, pointing
     * at the head, so array_id alone can't tell "ordinary job" from
     * "array element that isn't the head". */
    if (head == NULL || head->array_id != head->job_id)
        return NULL;

    int64_t job_id = head->job_id;

    for (int32_t index = head->array_start; index <= head->array_end;
         index += head->array_stride, job_id++) {
        if (index == array_index)
            return job_find(job_id);
    }

    return NULL; // array_index never assigned (off-stride or out of range)
}

static int dep_job_check(const struct job_data *job, enum dep_type type)
{
    switch (type) {
    case DEP_DONE:
        if (job->state == JOB_DONE)
            return 1;
        return 0;
    case DEP_EXIT:
        if (job->state == JOB_EXITED)
            return 1;
        return 0;
    case DEP_ENDED:
        if (job->state == JOB_DONE || job->state == JOB_EXITED)
            return 1;
        return 0;
    default:
        return 0;
    }
}

/* True if any job on lst has this array_id. Presence-only — stops at
 * the first match, never inspects state.
 */
static int array_has_member(const struct ll_list *lst, int64_t array_id)
{
    struct ll_list_entry *e;

    for (e = lst->head; e != NULL; e = e->next) {
        struct job_data *job = (struct job_data *) e;

        if (job->array_id == array_id)
            return 1;
    }

    return 0;
}

/*
 * Whole-array dependency: array_id refers to a first element
 * (job->job_id == job->array_id, see invariant in job_data).
 *
 * done/exit/ended can only ever be true for a job on
 * finish_jobs_list, so any element still on pend or run means the
 * array cannot be satisfied yet — checked first, and either one
 * short-circuits without touching finish_jobs_list at all. Only
 * once nothing of this array_id remains outstanding do we walk
 * finish_jobs_list and check every element's condition.
 */
static int dep_array_check(int64_t array_id, enum dep_type type)
{
    struct ll_list_entry *e;

    if (array_has_member(&pend_jobs_list, array_id))
        return 0;
    if (array_has_member(&run_jobs_list, array_id))
        return 0;

    for (e = finish_jobs_list.head; e != NULL; e = e->next) {
        struct job_data *job = (struct job_data *) e;

        if (job->array_id != array_id)
            continue;

        if (!dep_job_check(job, type))
            return 0;
    }

    return 1;
}

/*
 * dep_check_fn passed to dep_list_eval(). A missing job_id (purged,
 * killed, whatever) is simply unsatisfied, not a distinct error state
 * — same as any other not-yet-true condition, the job just keeps
 * pending.
 *
 * job_id == job->array_id && array_id != 0 means the reference is to
 * an array's first element; per policy that always means "the whole
 * array", never "just that one element". A job_id that happens to be
 * some other element of somebody else's array is an ordinary single
 * job reference — no special case needed, it falls out of the
 * invariant on its own.
 */
static int dep_call_eval(enum dep_type type, int64_t job_id, void *ctx)
{
    struct job_data *job;

    (void) ctx;

    job = job_find(job_id);
    if (job == NULL)
        return 0;

    if (job->array_id != 0 && job->array_id == job->job_id)
        return dep_array_check(job->array_id, type);

    if (dep_job_check(job, type) > 0)
        return 1;

    return 0;
}

/* Public: is job's dependency expression currently satisfied?
 * No expression at all (deps list empty) is trivially satisfied.
 */
int job_dep_satisfied(const struct job_data *job)
{
    if (job->deps.count == 0)
        return 1;

    /* consumed at the first dispatch: a job back to pending after a
     * reject or a missing report has its dependency satisfied, the
     * jobs it referenced may be purged by now */
    if (job->deps_done)
        return 1;

    int cc = dep_list_eval(&job->deps, dep_call_eval, NULL);
    if (cc > 0)
        return 1;

    return 0;
}

/*
 * job_deps_refcnt - adjust dep_refcnt by delta on every job referenced
 * by job's own dependency expression.
 *
 * Only DEP_DONE/DEP_EXIT/DEP_ENDED nodes carry a job_id, DEP_AND/DEP_OR/
 * DEP_NOT are operators and are skipped. A referenced job_id not found
 * is not an error here — job_dep_satisfied() already treats a missing
 * target as unsatisfied, there is nothing to hold a reference to.
 */
static void job_deps_refcnt(struct job_data *job, int delta)
{
    struct ll_list_entry *e;
    struct job_dep *d;

    for (e = job->deps.head; e != NULL; e = e->next) {
        struct job_data *target;

        d = (struct job_dep *) e;
        if (d->type != DEP_DONE && d->type != DEP_EXIT && d->type != DEP_ENDED)
            continue;

        target = job_find(d->job_id);
        if (target == NULL)
            continue;

        target->dep_refcnt += delta;
    }
}

/*
 * job_deps_hold - called once, when job becomes visible (job_commit).
 * Every job it depends on gets +1, so compaction knows not to purge
 * those records while job is still waiting on them.
 */
void job_deps_hold(struct job_data *job)
{
    job_deps_refcnt(job, 1);
}

/*
 * job_deps_release - called when job's dependency expression becomes
 * satisfied (sched.c, about to dispatch) or when job is killed/removed
 * while still pending on it (finish_pending_job). Either way job will
 * never consult these targets again.
 *
 * A job can be dispatched more than once (sbd reject, sbd missing
 * report), the release happens only the first time: deps_done marks
 * it, and is persisted so a replay does not hold again.
 */
void job_deps_release(struct job_data *job)
{
    if (job->deps.count == 0)
        return;

    if (job->deps_done)
        return;

    job_deps_refcnt(job, -1);
    job->deps_done = 1;
}

int job_init(void)
{
    ll_hash_init(&job_id_hash, 1021);
    ll_list_init(&pend_jobs_list);
    ll_list_init(&run_jobs_list);
    ll_list_init(&finish_jobs_list);
    ll_list_init(&orphan_jobs_list);

    LL_INFO("job structures initialized");

    assert_counters = 0;
    if (!ll_atoi(ll_params[LL_ASSERT_COUNTERS].val, &assert_counters)) {
        LL_ERRX("failed set assert_counters");
        assert_counters = 0;
    }
    LL_DEBUG("mbd asserting counters assert_counters=%d", assert_counters);

    int nj = jobs_replay();
    LL_INFO("num=%d jobs replayed", nj);

    return 0;
}

void mbd_new_job_reply(struct mbd_host *host, XDR *xdrs,
                       struct protocol_header *hdr)
{
    struct wire_job_reply r;
    memset(&r, 0, sizeof(r));
    if (!xdr_wire_job_reply(xdrs, &r)) {
        LL_ERR("xdr_wire_job_reply decode failed from=%s",
               chan_addr_str(host->sbd_chan));
        return;
    }

    LL_DEBUG("enter job=%ld", r.job_id);

    struct job_data *job = job_find(r.job_id);
    if (job == NULL) {
        LL_ERR("job=%ld not found from=%s - admin intervention required",
               r.job_id, chan_addr_str(host->sbd_chan));
        return;
    }

    /* frozen: no ack, sbd keeps the job and resends until the config
     * is fixed and the job heals, see replay_mark_orphans() */
    if (job->list_id == JOB_LIST_ORPHAN) {
        LL_ERRX("job=%ld is orphan, reply from sbd=%s not acked",
                r.job_id, host->net.name);
        return;
    }

    /* a job on every host: one reply per host, see everyhost.c. A
     * finished one falls through, killed by bkill -s 9 */
    if (job_every_host(job) && job->list_id == JOB_LIST_RUN) {
        every_host_reply(job, host, &r, hdr->status);
        return;
    }
    /* back to pending after every host was done, a resent reply */
    if (job_every_host(job) && job->list_id == JOB_LIST_PEND) {
        LL_INFO("job=%ld pending, reply from sbd=%s acked and ignored",
                r.job_id, host->net.name);
        job_reply_ack(host, r.job_id);
        return;
    }

    // Something went really wrong
    if (r.state == JOB_PENDING) {
        /* sbd rejected a job that bkill -s 9 already finished, the
         * messages crossed, see kill_running_job() */
        if (job->list_id == JOB_LIST_FINISH) {
            LL_INFO("job=%ld finished, reject from sbd=%s dropped",
                    r.job_id, host->net.name);
            return;
        }
        if (job->state == JOB_PENDING || job->state == JOB_HELD) {
            assert(job->list_id == JOB_LIST_PEND);
            LL_INFO("job=%ld duplicated event received", r.job_id);
            return;
        }

        LL_ERRX("job=%ld rejected by sbd=%s status=%d (%s)", r.job_id,
                chan_addr_str(host->sbd_chan), hdr->status,
                strerror(hdr->status));

        mbd_job_reject_dispatch(job);
        return;
    }

    int duplicate = 0;
    /* bkill -s 9 finished the job while sbd was starting it, the
     * messages crossed: ack the pid so sbd moves on to the finish,
     * change nothing, see kill_running_job() */
    if (job->list_id == JOB_LIST_FINISH) {
        LL_INFO("job=%ld finished, pid=%d from sbd=%s acked and discarded",
                r.job_id, r.pid, host->net.name);
        duplicate = 1;
    } else if (job->fork_time > 0) {
        LL_INFO("job=%ld fork duplicate from=%s", r.job_id,
                chan_addr_str(host->sbd_chan));
        duplicate = 1;
        // fall through
    }

    if (duplicate == 0) {
        job->pid = (pid_t) r.pid;
        job->fork_time = time(NULL);
        job->pid_wait_time = 0; /* got the pid, done waiting */
        job->state = JOB_RUNNING;
        /* the run limit counts from the first fork, a relocated job
         * keeps its original run_start */
        if (job->run_start == 0)
            job->run_start = job->fork_time;
        /* sbd owns the endpoint, mbd records it with the pid
         */
        service_job_running(job, host, r.ext_port);
        /* the job on its one host is rank 0 */
        job->ranks[0].pid = job->pid;
        job->ranks[0].fork_time = job->fork_time;
        job->ranks_forked = 1;
        event_job_rank_fork(job, 0);
    }

    job_reply_ack(host, r.job_id);

    LL_INFO("job=%ld pid=%d acked duplicate=%d", r.job_id, r.pid, duplicate);

}

/* The job ended, every host it ran on reported its finish, or its one
 * host did: release what it held, DONE or EXIT, finished list. The
 * caller set exit_status. failed: non zero, the job is EXIT. usage:
 * what sbd reported, summed over the hosts of a job on every host.
 */
void job_end(struct job_data *job, int failed,
             const struct wire_job_finish *usage)
{
    assert((job->state == JOB_RUNNING) || (job->state == JOB_SUSPENDED));

    job->end_time = time(NULL);

    LL_INFO("job=%ld usage mem=%luMB swap=%luMB cpu=%.2fs", job->job_id,
            usage->mem_mb, usage->swap_mb, usage->cpu_time);

    // this function depends on the state of the job not
    // being DONE|EXIT yet
    reset_host_resources(job);
    token_pool_release(job);

    // Update the queue counters before resetting the job state
    if (job->state == JOB_RUNNING)
        job->queue->num_run--;

    if (job->state == JOB_SUSPENDED)
        job->queue->num_susp--;

    job->queue->num_cpus_used -= job->res.num_cpus * job->run_nhosts;
    job->queue->num_hosts_used -= job->run_nhosts;
    job->queue->num_jobs--;

    if (failed == 0)
        job->state = JOB_DONE;
    else
        job->state = JOB_EXITED;

    job_move_list(job, &run_jobs_list, &finish_jobs_list, JOB_LIST_FINISH);
    job_array_element_finished(job);

    LL_INFO("job=%ld finish acked state=%s", job->job_id,
            job_state_str(job->state));

    // We free the job only when we compact the events file
    event_job_finish(job);
    if (job_write_usage(job, usage) < 0) {
        LL_ERR("job=%ld failed job_write_usage", job->job_id);
    }

    LL_DEBUG("job=%ld queue=%s num_pend=%d num_run=%d num_susp=%d",
             job->job_id, job->queue->name, job->queue->num_pend,
             job->queue->num_run, job->queue->num_susp);

    // debug code
    mbd_assert_counters();

    if (job_is_service(job))
        service_instance_finish(job->svc_inst);
}

/* Tell sbd it can forget the finish of job_id: mbd took it, or will
 * never need it. Only an orphan is not acked, it needs its finish
 * when the config is fixed. */
void job_finish_ack(struct mbd_host *n, int64_t job_id)
{
    struct wire_job_ack ack;
    memset(&ack, 0, sizeof(ack));
    ack.job_id = job_id;
    ack.ack_op = BATCH_JOB_FINISH;

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_JOB_FINISH_ACK;
    hdr.status = MBD_OK;

    if (enqueue_signed(n->sbd_chan, &hdr, &ack, LL_BUFSIZ_1K,
                       (bool_t(*)(XDR *, void *)) xdr_wire_job_ack) < 0) {
        LL_ERR("job=%ld enqueue_payload failed", job_id);
        return;
    }
}

void mbd_job_finish(struct mbd_host *n, XDR *xdrs)
{
    struct wire_job_finish f;

    memset(&f, 0, sizeof(f));
    if (!xdr_wire_job_finish(xdrs, &f)) {
        LL_ERR("xdr_wire_job_finish decode failed from=%s",
               chan_addr_str(n->sbd_chan));
        return;
    }

    LL_DEBUG("enter job=%ld", f.job_id);

    struct job_data *job = job_find(f.job_id);
    if (job == NULL) {
        LL_ERR("job=%ld not found from=%s", f.job_id,
               chan_addr_str(n->sbd_chan));
        job_finish_ack(n, f.job_id);
        return;
    }

    /* frozen: no ack, sbd keeps the finish and resends it until the
     * config is fixed and the job heals, see replay_mark_orphans() */
    if (job->list_id == JOB_LIST_ORPHAN) {
        LL_ERRX("job=%ld is orphan, finish from sbd=%s not acked",
                f.job_id, n->net.name);
        return;
    }

    /* the job must have been dispatched to this host, otherwise the
     * finish is not for this job, as when its id was reused after the
     * mbd state was removed: ignored and acked, mbd never needs it */
    if (job->state == JOB_PENDING) {
        LL_ERRX("job=%ld is pending, finish from sbd=%s ignored",
                job->job_id, n->net.name);
        job_finish_ack(n, f.job_id);
        return;
    }

    if (job->state == JOB_HELD) {
        LL_ERRX("job=%ld is held, finish from sbd=%s ignored",
                job->job_id, n->net.name);
        job_finish_ack(n, f.job_id);
        return;
    }

    if (job->run_nhosts == 0) {
        LL_ERRX("job=%ld was never dispatched, finish from sbd=%s ignored",
                job->job_id, n->net.name);
        job_finish_ack(n, f.job_id);
        return;
    }

    if (job_sbd_rank(job, n) < 0) {
        LL_ERRX("job=%ld was not dispatched to sbd=%s, finish ignored",
                job->job_id, n->net.name);
        job_finish_ack(n, f.job_id);
        return;
    }

    /* a job on every host: one finish per host, see everyhost.c. A
     * finished one falls through, killed by bkill -s 9 */
    if (job_every_host(job) && job->list_id == JOB_LIST_RUN) {
        every_host_finish(job, n, &f);
        return;
    }

    int duplicate = 0;
    if (job->end_time > 0) {
        LL_INFO("job=%ld finish duplicate from=%s", f.job_id,
                chan_addr_str(n->sbd_chan));
        duplicate = 1;

    }

    if (duplicate == 0) {
        /* rank 0 first, then the job */
        enum rank_end end = RANK_END_DONE;
        if (f.state != 0)
            end = RANK_END_EXIT;
        job_rank_done(job, 0, end, f.exit_status, &f);
        job->exit_status = f.exit_status;
        job_end(job, f.state, &f);
    }

    job_finish_ack(n, f.job_id);
}

char *job_state_str(int state)
{
    switch (state) {
    case JOB_PENDING:
        return "PEND";
    case JOB_HELD:
        return "HELD";
    case JOB_RUNNING:
        return "RUN";
    case JOB_SUSPENDED:
        return "SUSP";
    case JOB_EXITED:
        return "EXIT";
    case JOB_DONE:
        return "DONE";
    case JOB_ORPHAN:
        return "ORPHAN";
    default:
        return "BADSTATE";
    }
}

/* a stopped or continued job changes state on every host it runs on,
 * not only on the first one that got the signal, the same walk as
 * reset_host_resources(). Called after job->state changed */
static void job_hosts_state(struct job_data *job)
{
    for (int i = 0; i < job->run_nhosts; i++) {
        struct mbd_host *h = job->run_hosts[i];

        /* only an orphan runs on a stale host, nothing was charged */
        if (h->stale)
            continue;

        if (job->state == JOB_SUSPENDED) {
            h->num_run--;
            h->num_susp++;
        } else {
            h->num_susp--;
            h->num_run++;
        }
    }
}

void mbd_job_signal_reply(struct mbd_host *n, XDR *xdrs,
                          struct protocol_header *hdr)
{
    struct wire_job_sig sig;

    memset(&sig, 0, sizeof(sig));

    if (!xdr_wire_job_sig(xdrs, &sig)) {
        LL_ERR("xdr_wire_job_sig decode failed from=%s",
               chan_addr_str(n->sbd_chan));
        return;
    }

    LL_DEBUG("enter job=%ld sig=%d", sig.job_id, sig.sig);

    struct job_data *job = job_find(sig.job_id);
    if (job == NULL) {
        LL_ERRX("signal reply for unknown job=%ld sig=%d errno=%d from=%s",
                sig.job_id, sig.sig, hdr->status, chan_addr_str(n->sbd_chan));
        return;
    }

    /* frozen, mbd never signals an orphan, see replay_mark_orphans() */
    if (job->list_id == JOB_LIST_ORPHAN) {
        LL_ERRX("job=%ld is orphan, signal reply from sbd=%s ignored",
                job->job_id, n->net.name);
        return;
    }

    if (hdr->status != MBD_OK) {
        LL_ERRX("job=%ld signal=%d failed status=%d host=%s", job->job_id,
                sig.sig, hdr->status, n->net.name);
        return;
    }

    /* the state change is logged, a restart must find the job as sbd
     * left it: a suspended job comes back suspended, see
     * replay_job_susp(). A SIGCONT to a job already running changes
     * nothing, see signal_one_job() */
    if ((sig.sig == SIGSTOP || sig.sig == SIGTSTP)
        && job->state == JOB_RUNNING) {
        job->state = JOB_SUSPENDED;
        job->susp_time = time(NULL);
        job->queue->num_run--;
        job->queue->num_susp++;
        job_hosts_state(job);
        event_job_susp(job);
    } else if (sig.sig == SIGCONT && job->state == JOB_SUSPENDED) {
        job->state = JOB_RUNNING;
        job->susp_time = 0;
        job->queue->num_susp--;
        job->queue->num_run++;
        job_hosts_state(job);
        event_job_resume(job);
    }

    LL_DEBUG("job=%ld queue=%s num_pend=%d num_run=%d num_susp=%d",
             job->job_id, job->queue->name, job->queue->num_pend,
             job->queue->num_run, job->queue->num_susp);

    LL_INFO("job=%ld signal=%d delivered host=%s", job->job_id, sig.sig,
            n->net.name);
    // debug
    mbd_assert_counters();
}

/* This is a debug routing enable with LL_ASSERT_COUNTERS=1 in
 * ll.conf. Cross check counters computationally expensive.
 */
void mbd_assert_counters(void)
{
    struct ll_list_entry *e;
    struct ll_list_entry *je;

    if (!assert_counters)
        return;

    for (e = host_list.head; e != NULL; e = e->next) {
        struct mbd_host *h = (struct mbd_host *) e;
        int num_jobs = 0;
        int num_run = 0;
        int num_susp = 0;
        int num_cpus_used = 0;
        int num_gpu_used = 0;

        /* free_cpu < 0 is legal: NCPU lowered in llb.hosts while jobs
         * ran, the host drains and gets nothing new */

        for (je = run_jobs_list.head; je != NULL; je = je->next) {
            struct job_data *job = (struct job_data *) je;

            if (!job_uses_host(job, h))
                continue;

            num_jobs++;
            num_cpus_used += job->res.num_cpus;
            num_gpu_used += job->res.num_gpus;
            if (job->state == JOB_SUSPENDED)
                num_susp++;
            else if (job->state == JOB_RUNNING)
                num_run++;
            else
                assert(0);
        }

        /* orphans still running hold the host, see replay_rebuild_counters() */
        for (je = orphan_jobs_list.head; je != NULL; je = je->next) {
            struct job_data *job = (struct job_data *) je;

            if (!job_uses_host(job, h))
                continue;

            num_jobs++;
            num_cpus_used += job->res.num_cpus;
            num_gpu_used += job->res.num_gpus;
            if (job->state == JOB_SUSPENDED)
                num_susp++;
            else if (job->state == JOB_RUNNING)
                num_run++;
            else
                assert(0);
        }

        /* gpu ids in use on the host. More asked than the host has is
         * legal after its GPU count was lowered under running jobs:
         * then all are in use, see gpu_ids_mark_inuse() */
        int gpu_used = h->res.gpu.count - gpu_ids_count_free(&h->res.gpu);
        if (num_gpu_used > h->res.gpu.count)
            num_gpu_used = h->res.gpu.count;

        /* This is the core of the function compare what we have
         * count based on the running jobs with the counters
         * on the host.
         */
        if (h->num_jobs != num_jobs || h->num_run != num_run ||
            h->num_susp != num_susp || h->num_cpus_used != num_cpus_used ||
            gpu_used != num_gpu_used) {
            LL_ERRX("host=%s bad counters jobs=%d/%d run=%d/%d susp=%d/%d "
                    "cpus_used=%d/%d gpus_used=%d/%d",
                    h->net.name, h->num_jobs, num_jobs, h->num_run, num_run,
                    h->num_susp, num_susp, h->num_cpus_used, num_cpus_used,
                    gpu_used, num_gpu_used);
            assert(0);
        }
    }

    for (e = queue_list.head; e != NULL; e = e->next) {
        struct mbd_queue *q = (struct mbd_queue *) e;
        int num_jobs = 0;
        int num_pend = 0;
        int num_run = 0;
        int num_susp = 0;
        int num_held = 0;
        int num_cpus_used = 0;
        int num_hosts_used = 0;

        for (je = pend_jobs_list.head; je != NULL; je = je->next) {
            struct job_data *job = (struct job_data *) je;
            if (job->queue != q)
                continue;
            num_jobs++;
            if (job->state == JOB_HELD)
                num_held++;
            else if (job->state == JOB_PENDING)
                num_pend++;
            else
                assert(0);
        }

        for (je = run_jobs_list.head; je != NULL; je = je->next) {
            struct job_data *job = (struct job_data *) je;
            if (job->queue != q)
                continue;
            num_jobs++;
            num_cpus_used += job->res.num_cpus * job->run_nhosts;
            num_hosts_used += job->run_nhosts;
            if (job->state == JOB_SUSPENDED)
                num_susp++;
            else if (job->state == JOB_RUNNING)
                num_run++;
            else
                assert(0);
        }

        /* orphans count in their queue, see replay_rebuild_counters() */
        for (je = orphan_jobs_list.head; je != NULL; je = je->next) {
            struct job_data *job = (struct job_data *) je;
            if (job->queue != q)
                continue;
            num_jobs++;
            switch (job->state) {
            case JOB_HELD:
                num_held++;
                break;
            case JOB_PENDING:
                num_pend++;
                break;
            case JOB_RUNNING:
                num_run++;
                num_cpus_used += job->res.num_cpus * job->run_nhosts;
                num_hosts_used += job->run_nhosts;
                break;
            case JOB_SUSPENDED:
                num_susp++;
                num_cpus_used += job->res.num_cpus * job->run_nhosts;
                num_hosts_used += job->run_nhosts;
                break;
            default:
                assert(0);
            }
        }

        /* Compare the counters based on the running and pending jobs with
         * the queue counters
         */
        if (q->num_jobs != num_jobs || q->num_pend != num_pend ||
            q->num_run != num_run || q->num_susp != num_susp ||
            q->num_held != num_held || q->num_cpus_used != num_cpus_used ||
            q->num_hosts_used != num_hosts_used) {
            LL_ERRX("queue=%s bad counters jobs=%d/%d pend=%d/%d run=%d/%d "
                    "susp=%d/%d held=%d/%d cpus_used=%d/%d hosts_used=%d/%d",
                    q->name, q->num_jobs, num_jobs, q->num_pend, num_pend,
                    q->num_run, num_run, q->num_susp, num_susp, q->num_held,
                    num_held, q->num_cpus_used, num_cpus_used,
                    q->num_hosts_used, num_hosts_used);
            assert(0);
        }
    }
}

int job_move(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_job_move wm;
    memset(&wm, 0, sizeof(wm));
    if (!xdr_wire_job_move(xdrs, &wm)) {
        LL_ERRX("xdr_wire_job_move failed");
        return -1;
    }

    LL_DEBUG("enter job=%ld", wm.job_id);

    struct job_data *job = job_find(wm.job_id);
    if (job == NULL) {
        LL_ERRX("job=%ld not found", wm.job_id);
        enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, ESRCH);
        return 0;
    }

    if (job->list_id == JOB_LIST_ORPHAN) {
        LL_ERRX("job=%ld is orphan, move refused", wm.job_id);
        enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, EPERM);
        return 0;
    }

    if (job->state != JOB_PENDING && job->state != JOB_HELD) {
        LL_ERRX("job=%ld state=%s not movable", wm.job_id,
                job_state_str(job->state));
        enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, EINVAL);
        return 0;
    }

    struct mbd_queue *to = ll_hash_search(&queue_name_hash, wm.to_queue);
    if (to == NULL) {
        LL_ERRX("job=%ld queue=%s not found", wm.job_id, wm.to_queue);
        enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, ESRCH);
        return 0;
    }

    if (job->uid != hdr->uid && !is_manager(hdr->uid)) {
        LL_ERRX("job=%ld of uid=%d cannot be moved by uid=%d", job->job_id,
                job->uid, hdr->uid);
        enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, EPERM);
        return 0;
    }

    if (!queue_user_allowed(to, job->user)) {
        LL_ERRX("job=%ld user=%s not allowed in queue=%s", wm.job_id,
                job->user, to->name);
        enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, EPERM);
        return 0;
    }

    if (!queue_cpus_fit(to, job)) {
        enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, EINVAL);
        return 0;
    }

    /* update counters on from queue */
    struct mbd_queue *from = job->queue;
    if (job->state == JOB_PENDING)
        from->num_pend--;
    else
        from->num_held--;
    from->num_jobs--;

    event_job_move(job, to->name);

    job->queue = to;

    /* update counters on to queue */
    if (job->state == JOB_PENDING)
        to->num_pend++;
    else
        to->num_held++;
    to->num_jobs++;

    LL_INFO("job=%ld moved from=%s to=%s", wm.job_id, from->name, to->name);

    enqueue_header(chan_id, BATCH_JOB_MOVE_ACK, MBD_OK);

    mbd_assert_counters();
    return 0;
}

/* -----------------------------------------------------------
 * job signal
 * -----------------------------------------------------------
 */
static int finish_pending_job(struct job_data *job,
                              const struct wire_job_sig *ws)
{
    LL_INFO("job=%ld sig=%d -> EXIT", job->job_id, ws->sig);
    job->signal_time = job->end_time = time(NULL);

    /* a pending orphan is killed by bkill -s 9 only, its queue may be
     * stale and was not counted, see replay_rebuild_counters() */
    struct ll_list *from = &pend_jobs_list;
    if (job->list_id == JOB_LIST_ORPHAN)
        from = &orphan_jobs_list;

    if (!job->queue->stale) {
        if (job->state == JOB_PENDING)
            job->queue->num_pend--;

        if (job->state == JOB_HELD)
            job->queue->num_held--;

        job->queue->num_jobs--;
    }

    job->state = JOB_EXITED;
    job_deps_release(job);
    event_job_signal(job, ws);
    event_job_finish(job);
    job_move_list(job, from, &finish_jobs_list, JOB_LIST_FINISH);
    job_array_element_finished(job);

    return MBD_OK;
}

static int stop_pending_job(struct job_data *job, const struct wire_job_sig *ws)
{
    if (job->state == JOB_HELD)
        return MBD_OK;

    job->state = JOB_HELD;
    job->signal_time = time(NULL);
    LL_INFO("job=%ld sig=%d -> PSUSP", job->job_id, ws->sig);
    event_job_signal(job, ws);
    event_job_pend_susp(job);

    job->queue->num_pend--;
    job->queue->num_held++;
    LL_DEBUG("job=%ld queue=%s num_pend=%d num_run=%d num_susp=%d num_held=%d",
             job->job_id, job->queue->name, job->queue->num_pend, job->queue->num_run,
             job->queue->num_susp, job->queue->num_held);

    return MBD_OK;
}

static int resume_pending_job(struct job_data *job,
                              const struct wire_job_sig *ws)
{
    if (!(job->state == JOB_HELD))
        return MBD_OK;

    job->state = JOB_PENDING;
    job->signal_time = time(NULL);
    LL_INFO("job=%ld sig=%d -> PEND", job->job_id, ws->sig);
    event_job_signal(job, ws);
    event_job_pend_resume(job);

    job->queue->num_held--;
    job->queue->num_pend++;
    LL_DEBUG("job=%ld queue=%s num_pend=%d num_run=%d num_susp=%d num_held=%d",
             job->job_id, job->queue->name, job->queue->num_pend, job->queue->num_run,
             job->queue->num_susp, job->queue->num_held);

    return MBD_OK;
}

/*
 * bkill -s 9 on a running, suspended or dispatched job, orphan or not.
 * No mercy, like kill -9: mbd finishes the job now, as if sbd had
 * reported the finish, and tells sbd to kill it if sbd is there. If
 * sbd is not there the kill is only logged, the job ends anyway.
 *
 * The job keeps end_time and run_hosts on the finished list: a pid
 * reply, a reject or a finish crossing the kill on the wire meets a
 * finished job and is acked or dropped, see mbd_new_job_reply() and
 * mbd_job_finish(). bservices -d gets here too, see
 * service_delete_instance(). The run limit sends SIGKILL through
 * signal_running_job() and waits for sbd, it never gets here.
 *
 * A job killed while its sbd is disconnected is no longer in the run
 * list mbd sends when sbd registers again: sbd kills it then, see
 * sbd_register_ack().
 */
int kill_running_job(struct job_data *job, struct wire_job_sig *req)
{
    LL_DEBUG("enter job=%ld", job->job_id);
    struct mbd_queue *q = job->queue;
    struct ll_list *from = &run_jobs_list;
    if (job->list_id == JOB_LIST_ORPHAN)
        from = &orphan_jobs_list;

    assert(job->state == JOB_RUNNING || job->state == JOB_SUSPENDED);

    if (signal_running_job(job, req) != MBD_OK) {
        job->signal_time = time(NULL);
        event_job_signal(job, req);
    }

    /* host counters depend on the state, release before changing it */
    reset_host_resources(job);
    token_pool_release(job);

    /* a stale queue was not counted, see replay_rebuild_counters() */
    if (!q->stale) {
        if (job->state == JOB_RUNNING)
            q->num_run--;
        else
            q->num_susp--;
        q->num_cpus_used -= job->res.num_cpus * job->run_nhosts;
        q->num_hosts_used -= job->run_nhosts;
        q->num_jobs--;
    }

    job->end_time = time(NULL);
    job->exit_status = SIGKILL; /* the wait status sbd would report */
    job->state = JOB_EXITED;

    job_move_list(job, from, &finish_jobs_list, JOB_LIST_FINISH);
    job_array_element_finished(job);
    event_job_finish(job);

    LL_INFO("job=%ld killed -9 on host=%s, finished by mbd", job->job_id,
            job->run_hosts[0]->net.name);

    mbd_assert_counters();

    return MBD_OK;
}

/*
 * signal_one_job - state machine for signaling a single, already-
 * resolved job. Shared by the ordinary job_id path in jobs_signal()
 * and by signal_array() below, so the two can't drift apart.
 */
static int signal_one_job(uint32_t uid, struct job_data *job,
                          struct wire_job_sig *req)
{
    LL_DEBUG("enter job=%ld sig=%d", job->job_id, req->sig);
    if (job->uid != uid && !is_manager(uid)) {
        LL_ERR("job=%ld uid=%d not owned by signaling uid=%d", job->job_id,
               job->uid, uid);
        return EPERM;
    }

    /* frozen until the config is fixed, see replay_mark_orphans().
     * Only bkill -s 9 gets through, it ends the job for good. */
    if (job->list_id == JOB_LIST_ORPHAN && req->sig != SIGKILL) {
        LL_ERRX("job=%ld is orphan, signal=%d refused", job->job_id,
                req->sig);
        return EPERM;
    }

    if (job->state == JOB_DONE || job->state == JOB_EXITED) {
        LL_DEBUG("job_signal: job=%ld already finished", job->job_id);
        return EINVAL;
    }

    if ((req->sig == SIGSTOP || req->sig == SIGTSTP) &&
        (job->state == JOB_SUSPENDED || job->state == JOB_HELD)) {
        LL_DEBUG("job_signal: job=%ld already suspended no-op", job->job_id);
        return MBD_OK;
    }

    /* a SIGCONT to a running job goes to sbd anyway: harmless to a
     * running process, and it frees one mbd wrongly thinks running */
    if (req->sig == SIGCONT && job->state == JOB_PENDING) {
        LL_DEBUG("job_signal: job=%ld SIGCONT no-op", job->job_id);
        return MBD_OK;
    }

    req->job_id = job->job_id;

    if (job->state == JOB_PENDING || job->state == JOB_HELD)
        return signal_pending_job(job, req);

    if (req->sig == SIGKILL)
        return kill_running_job(job, req);

    int cc = signal_running_job(job, req);
    if (cc != 0) {
        LL_ERRX("failed signal running job=%ld signal=%d", job->job_id,
                req->sig);
        return -1;
    }

    return 0;
}

/*
 * signal_array - best-effort signal every element of an array,
 * reached directly from the head instead of scanning pend/run lists.
 * head must already be confirmed as an array head (array_id ==
 * job_id) by the caller. Real job_ids are consecutive from the
 * head's own job_id across the array's index range, so each element
 * is one job_find() away.
 *
 * A missing element (job_find() == NULL, already compacted) or a
 * finished one is not counted -- matches the old scan's contract of
 * never considering finished jobs part of a bulk signal.
 */
static int signal_array(uint32_t uid, const struct job_data *head,
                        struct wire_job_sig *req)
{
    int64_t job_id = head->job_id;
    int n = 0;

    for (int32_t index = head->array_start; index <= head->array_end;
         index += head->array_stride, job_id++) {
        struct job_data *job = job_find(job_id);
        if (job == NULL)
            continue;

        if (job->state == JOB_DONE || job->state == JOB_EXITED)
            continue;

        if (job->uid != uid && !is_manager(uid))
            continue;

        // Best effort, even if one fails keep going
        signal_one_job(uid, job, req);
        n++;
    }

    return n;
}

/*
 * Walk pending + running jobs and best-effort signal every one owned
 * by uid. This is "bkill 0" only now -- there is no job_id to resolve
 * a head from, so a full walk is unavoidable. Array-scoped signaling
 * goes through signal_array() instead, straight off the head.
 */
static int signal_jobs_scan(uint32_t uid, struct wire_job_sig *req)
{
    struct ll_list_entry *e;
    struct ll_list_entry *next;
    struct job_data *job;
    int n = 0;

    for (e = pend_jobs_list.head; e != NULL; e = next) {
        next = e->next;
        job = (struct job_data *) e;

        assert(job->state == JOB_PENDING || job->state == JOB_HELD);

        if (job_is_service(job)) {
            LL_DEBUG("job=%ld is a service job; skipping bulk signaling",
                     job->job_id);
            continue;
        }

        if (job->uid != uid && !is_manager(uid))
            continue;

        n++;
        req->job_id = job->job_id;
        // Best effort, even if one failed keep going
        signal_pending_job(job, req);
    }
    /* kill_running_job() moves the job off the list, keep next */
    for (e = run_jobs_list.head; e != NULL; e = next) {
        next = e->next;
        job = (struct job_data *) e;

        assert(job->run_hosts[0]);

        if (job_is_service(job))
            continue;

        if (job->uid != uid && !is_manager(uid))
            continue;

        /* -9 has no mercy, a disconnected host does not stop it */
        if (req->sig == SIGKILL) {
            n++;
            req->job_id = job->job_id;
            kill_running_job(job, req);
            continue;
        }

        if (job->run_hosts[0]->sbd_chan < 0) {
            LL_INFO("job=%ld unknown on disconnected host=%s cannot signal it",
                    job->job_id, job->run_hosts[0]->net.name);
            continue;
        }

        assert(job->state == JOB_RUNNING || job->state == JOB_SUSPENDED);

        n++;
        req->job_id = job->job_id;
        // Best effort, even if one fails keep going
        signal_running_job(job, req);
    }

    return n;
}

int jobs_signal(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_job_sig req;
    memset(&req, 0, sizeof(req));
    if (!xdr_wire_job_sig(xdrs, &req)) {
        LL_ERR("job_signal: xdr decode failed chan_id=%d", chan_id);
        return enqueue_header(chan_id, BATCH_JOB_SIGNAL_ACK, EPROTO);

    }
    // save the uid coming from the header rather then the protocol
    req.uid = hdr->uid;

    LL_DEBUG("enter job=%ld array_index=%d by uid=%u sig=%d chan_id=%d",
             req.job_id, req.array_index, req.uid, req.sig, chan_id);

    if (req.job_id == 0) {
        signal_jobs_scan(hdr->uid, &req);
        return enqueue_header(chan_id, BATCH_JOB_SIGNAL_ACK, MBD_OK);
    }

    struct job_data *job = job_find(req.job_id);
    if (job != NULL && job_is_service(job)) {
        LL_INFO("job=%ld is a service job; use bservices -d host:port",
                job->job_id);
        return enqueue_header(chan_id, BATCH_JOB_SIGNAL_ACK, EOPNOTSUPP);
    }

    if (req.array_index != 0) {
        /*
         * N[m]: one specific array element. Behaves exactly like
         * bkill on an ordinary job_id from here on — falls into the
         * same state machine below.
         */
        job = job_find_array(req.job_id, req.array_index);
        if (job == NULL) {
            LL_INFO("job_signal: array_id=%ld[%d] not found", req.job_id,
                    req.array_index);
            return enqueue_header(chan_id, BATCH_JOB_SIGNAL_ACK, ESRCH);
        }
        /*
         * job_find_array matches by (array_id, array_index), not by
         * job_id — req.job_id still holds the array_id the client
         * typed, not this element's real job_id. Everything below,
         * including the wire_job_sig payload forwarded to sbd, must
         * use the element's actual job_id from here on.
         */
        req.job_id = job->job_id;
    } else {
        /*
         * Bare N. array_element_cnt guarantees job_find() alone tells
         * us whether N is an array head — no speculative scan needed
         * to find out first. job->array_id == job->job_id is the
         * head invariant (see dep_call_eval); anything else, N is
         * either an ordinary job or a non-head array element, and
         * either way falls straight into the shared state machine
         * below on that job itself.
         */
        job = job_find(req.job_id);
        if (job == NULL) {
            LL_INFO("job_signal: job=%ld not found", req.job_id);
            return enqueue_header(chan_id, BATCH_JOB_SIGNAL_ACK, ESRCH);
        }

        if (job->array_id != 0 && job->array_id == job->job_id) {
            assert(job->array_index == job->array_start);

            if (signal_array(hdr->uid, job, &req) > 0)
                return enqueue_header(chan_id, BATCH_JOB_SIGNAL_ACK, MBD_OK);
            /* every element already finished -- fall through, job
             * (the head) still resolves and reports EINVAL below */
        }
    }

    int cc = signal_one_job(hdr->uid, job, &req);
    return enqueue_header(chan_id, BATCH_JOB_SIGNAL_ACK, cc);
}

int signal_running_job(struct job_data *job, const struct wire_job_sig *ws)
{
    /* a job on every host: the signal goes to every host */
    if (job_every_host(job)) {
        int cc = every_host_signal(job, ws);
        return cc;
    }

    if (job->run_hosts[0]->sbd_chan < 0) {
        LL_INFO("job=%ld unknown on disconnected host=%s cannot signal it",
                job->job_id, job->run_hosts[0]->net.name);
        return EAGAIN;
    }
    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_SBD_JOB_SIGNAL;
    hdr.status = MBD_OK;

    if (enqueue_signed(job->run_hosts[0]->sbd_chan, &hdr, (void *) ws,
                       LL_BUFSIZ_1K,
                       (bool_t(*)(XDR *, void *)) xdr_wire_job_sig) < 0) {
        LL_ERR("job=%ld enqueue_payload failed", job->job_id);
        return EAGAIN;
    }

    job->signal_time = time(NULL);
    event_job_signal(job, ws);

    LL_INFO("job=%ld sig=%d sent to sbd=%s", job->job_id, ws->sig,
            job->run_hosts[0]->net.name);

    return MBD_OK;
}

int signal_pending_job(struct job_data *job, const struct wire_job_sig *ws)
{
    LL_DEBUG("enter job=%ld sig=%d", job->job_id, ws->sig);
    switch (ws->sig) {
    case SIGTERM:
    case SIGINT:
    case SIGKILL:
        return finish_pending_job(job, ws);
    case SIGSTOP:
    case SIGTSTP:
        return stop_pending_job(job, ws);
    case SIGCONT:
        return resume_pending_job(job, ws);
    default:
        LL_DEBUG("signal_pending_job: job=%ld sig=%d unsupported",
                 job->job_id, ws->sig);
        return EINVAL;
    }
}

/* term_time is absolute, run_start + run_limit counts from the
 * first fork, both span the whole life of the job across relocations
 */
int job_time_expired(const struct job_data *job, time_t now)
{
    if (job->term_time > 0 && now >= job->term_time)
        return 1;

    if (job->run_limit > 0 && job->run_start > 0
        && now >= job->run_start + job->run_limit)
        return 1;

    return 0;
}

/* The job ran out of time while pending: never dispatched before its
 * term_time, or a relocated job whose run limit expired. Dispatching
 * it would only get it killed, finish it here.
 */
void job_expire_pending(struct job_data *job)
{
    assert(job->state == JOB_PENDING);

    struct wire_job_sig sig;
    memset(&sig, 0, sizeof(sig));
    sig.job_id = job->job_id;
    sig.sig = SIGKILL;
    sig.uid = mbd_mgr.uid;

    LL_INFO("job=%ld time expired while pending term_time=%ld "
            "run_start=%ld run_limit=%d", job->job_id, job->term_time,
            job->run_start, job->run_limit);

    finish_pending_job(job, &sig);

    if (job_is_service(job))
        service_pending_finished(job->svc_inst);
}

/* seconds between SIGTERM and SIGKILL, same grace as sbd's terminate */
#define RUN_LIMIT_GRACE 60

/* Run limit spans relocations, only mbd sees the whole life of the
 * job, so mbd enforces it. A dispatched job without pid is in the
 * dispatch window, its clock has not started. SIGTERM at the limit,
 * then SIGKILL every grace period until sbd reports the finish. A
 * signal not sent because sbd is disconnected leaves signal_time
 * untouched, so it is retried on the next tick.
 */
void jobs_run_limit_check(void)
{
    time_t now = time(NULL);

    for (struct ll_list_entry *e = run_jobs_list.head; e != NULL;
         e = e->next) {
        struct job_data *job = (struct job_data *) e;

        if (job->run_limit <= 0 || job->pid == 0)
            continue;

        time_t deadline = job->run_start + job->run_limit;
        if (now < deadline)
            continue;

        struct wire_job_sig sig;
        memset(&sig, 0, sizeof(sig));
        sig.job_id = job->job_id;
        sig.uid = mbd_mgr.uid;

        if (job->signal_time < deadline)
            sig.sig = SIGTERM;
        else if (now >= job->signal_time + RUN_LIMIT_GRACE)
            sig.sig = SIGKILL;
        else
            continue;

        LL_INFO("job=%ld run_limit=%d reached run_start=%ld sig=%d",
                job->job_id, job->run_limit, job->run_start, sig.sig);

        int rc = signal_running_job(job, &sig);
        if (rc != MBD_OK)
            LL_ERRX("job=%ld run limit signal=%d not sent rc=%d",
                    job->job_id, sig.sig, rc);
    }
}

/* A dispatched job without pid shows as DISP. A connected sbd resends
 * the pid until acked, if it stays silent for PID_TIMEOUT something
 * is wrong: sbd hosed, or a reply lost. Treat the sbd as unresponsive
 * and close its channel. Its jobs show UNKNOWN, like for any
 * disconnected sbd, and when it registers again the run list resyncs
 * the job: pid resent, or BATCH_JOB_MISSING and back to pending.
 * A disconnected sbd is skipped, its registration resolves the job.
 * Checked every PID_TIMEOUT seconds, no need to do it more often.
 */
void jobs_pid_timeout_check(void)
{
    static time_t last_check;
    time_t now = time(NULL);

    if (now - last_check < PID_TIMEOUT)
        return;
    last_check = now;

    for (struct ll_list_entry *e = run_jobs_list.head; e != NULL;
         e = e->next) {
        struct job_data *job = (struct job_data *) e;
        struct mbd_host *h = job->run_hosts[0];

        /* a job on every host waits for a pid from each host */
        if (job_every_host(job)) {
            every_host_pid_timeout(job, now);
            continue;
        }

        if (job->state != JOB_RUNNING || job->pid != 0)
            continue;
        if (h->sbd_chan < 0)
            continue;
        if (now - job->pid_wait_time < PID_TIMEOUT)
            continue;

        LL_ERRX("job=%ld no pid from sbd=%s in %ld secs, disconnecting it",
                job->job_id, h->net.name,
                (long) (now - job->pid_wait_time));
        mbd_sbd_disconnect(h);
    }
}

int job_priority(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_job_priority wp;
    memset(&wp, 0, sizeof(wp));
    if (!xdr_wire_job_priority(xdrs, &wp)) {
        LL_ERRX("xdr_wire_job_priority failed");
        return -1;
    }

    LL_DEBUG("enter job=%ld", wp.job_id);

    struct job_data *job = job_find(wp.job_id);
    if (job == NULL) {
        LL_INFO("job=%ld not found", wp.job_id);
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, ESRCH);
    }

    if (job->list_id == JOB_LIST_ORPHAN) {
        LL_ERRX("job=%ld is orphan, priority change refused", wp.job_id);
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, EPERM);
    }

    if (job->state == JOB_DONE || job->state == JOB_EXITED) {
        LL_INFO("job_priority: job=%ld already finished", wp.job_id);
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, EINVAL);
    }

    /* ownership check — admin can bypass */
    if (job->uid != (uid_t) hdr->uid && !is_manager(hdr->uid)) {
        LL_INFO("job=%ld uid=%u not owner", wp.job_id, hdr->uid);
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, EPERM);
    }

    /* non-admin cannot exceed queue priority */
    if (!is_manager(hdr->uid) && wp.priority > job->queue->priority) {
        LL_INFO("job=%ld priority=%d exceeds queue=%d", wp.job_id,
                wp.priority, job->queue->priority);
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, EPERM);
    }

    if (wp.priority < 0) {
        LL_INFO("job=%ld invalid priority=%d specified", job->job_id,
                wp.priority);
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, EINVAL);
    }

    // Admin with this operation can jump queue
    int32_t old_priority = job->priority;
    if (wp.priority > old_priority && !is_manager(hdr->uid))
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, EPERM);

    if (wp.priority == old_priority)
        return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, MBD_OK);
    job->priority = wp.priority;

    event_job_priority(job, old_priority);

    LL_INFO("job=%ld priority old=%d new=%d", wp.job_id, old_priority,
            job->priority);

    return enqueue_header(chan_id, BATCH_JOB_PRIORITY_ACK, MBD_OK);
}

// Count the number of free gpu ids on the device
int gpu_ids_count_free(const struct mbd_gpu *g)
{
    int free = 0;

    for (int i = 0; i < g->count; i++) {
        if (g->ids[i].in_use == 0)
            free++;
    }
    return free;
}

/* Mark num_gpus devices as free. This is called after job finishes.
 * Fewer than num_gpus in use is legal: the GPU count was lowered in
 * llb.hosts while the job ran.
 */
int gpu_ids_mark_free(struct mbd_gpu *g, int num_gpus)
{
    int freed = 0;

    for (int i = 0; i < g->count && freed < num_gpus; i++) {
        if (g->ids[i].in_use == 1) {
            g->ids[i].in_use = 0;
            freed++;
        }
    }
    if (freed < num_gpus)
        LL_INFO("gpu ids=%s freed=%d of %d, GPU count lowered under a "
                "running job", g->gpu_ids, freed, num_gpus);
    return freed;
}

/* Mark num_gpus devices as used. This is called after scheduling
 * and after replay to restore the in use device ids. Fewer free than
 * num_gpus is legal after the GPU count was lowered in llb.hosts: all
 * are marked, the host has none free until it drains.
 */
int gpu_ids_mark_inuse(struct mbd_gpu *g, int num_gpus)
{
    int marked = 0;

    for (int i = 0; i < g->count && marked < num_gpus; i++) {
        if (g->ids[i].in_use == 0) {
            g->ids[i].in_use = 1;
            marked++;
        }
    }
    if (marked < num_gpus)
        LL_INFO("gpu ids=%s marked=%d of %d, GPU count lowered under "
                "running jobs", g->gpu_ids, marked, num_gpus);
    return marked;
}
