/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <assert.h>

#include "base/lib/ll.list.h"
#include "base/lib/ll.hash.h"
#include "base/lib/ll.syslog.h"
#include "batch/mbd/mbd.h"

#define SCHED_SORT_BUF_MAX 131072 /* 1M of pointers — no alloc in hot path */
static struct ll_list_entry *sort_buf[SCHED_SORT_BUF_MAX];

static int pend_job_cmp(const void *a, const void *b)
{
    const struct job_data *ja = *(const struct job_data **) a;
    const struct job_data *jb = *(const struct job_data **) b;
    int r;

    /* 1. queue priority (higher = first) */
    r = jb->queue->priority - ja->queue->priority;
    if (r != 0)
        return r;

    /* 2. job priority */
    r = jb->priority - ja->priority;
    if (r != 0)
        return r;

    /* 3. job_id: lower = older = first */
    if (ja->job_id < jb->job_id)
        return -1;

    if (ja->job_id > jb->job_id)
        return 1;

    return 0;
}

static int host_plan_cmp(const void *a, const void *b)
{
    const struct mbd_host *ha = *(const struct mbd_host **) a;
    const struct mbd_host *hb = *(const struct mbd_host **) b;

    return ha->res.free_cpu - hb->res.free_cpu;
}

/* Runs on every timer tick, also with no pending job, so the taint
 * expires on time and bhosts is honest about it. A tainted host is
 * not HOST_OK and is skipped as any other.
 */
static int mark_candidates(void)
{
    struct ll_list_entry *e;
    int free_slots = 0;
    time_t now = time(NULL);

    for (e = host_list.head; e; e = e->next) {
        struct mbd_host *h = (struct mbd_host *) e;

        h->candidate = 0;

        if ((h->state & HOST_TAINTED) && now - h->taint_time >= TAINT_TIME) {
            h->state &= ~HOST_TAINTED;
            h->taint_time = 0;
            LL_INFO("host=%s taint expired", h->net.name);
        }

        if (h->state != HOST_OK)
            continue;
        if (h->sbd_chan < 0)
            continue;
        if (h->res.free_cpu <= 0)
            continue;

        h->candidate = 1;
        free_slots += h->res.free_cpu;
    }

    return free_slots;
}

static int job_is_ready(const struct job_data *job)
{
    /*
     * Only true pending jobs are schedulable.
     * HELD jobs live on the pending list too, but must never be
     * dispatched by the scheduler.
     */
    if (!(job->state == JOB_PENDING))
        return 0;
    if (job->begin_time > 0 && job->begin_time > time(NULL))
        return 0;

    return 1;
}

static int host_in_queue_group(const struct mbd_host *h,
                               const struct job_data *job)
{
    int n = ll_hash_contains(&job->queue->host_hash, h->net.name);
    if (n == 1) {
        LL_DEBUG("job=%ld host=%s is member of queue=%s", job->job_id,
                 h->net.name, job->queue->name);
        return 1;
    }
    LL_DEBUG("job=%ld host=%s is not member of queue=%s", job->job_id,
             h->net.name, job->queue->name);
    return 0;
}

static enum pend_reason diag_reason(struct pend_diag *diag)
{
    if (diag->exclusive)
        return PEND_HOST_EXCLUSIVE;
    if (diag->gpu_model)
        return PEND_GPU_MODEL;
    if (diag->no_gpus)
        return PEND_NOT_ENOUGH_GPUS;
    if (diag->no_mem)
        return PEND_NOT_ENOUGH_MEM;
    if (diag->no_storage)
        return PEND_NOT_ENOUGH_STORAGE;
    if (diag->no_cpus)
        return PEND_NOT_ENOUGH_CPUS;
    if (diag->not_in_queue)
        return PEND_NO_HOSTS;
    return PEND_NO_HOSTS;
}

static struct mbd_host **host_plan;

static int build_plan_array(void)
{
    if (host_plan)
        return 0;

    int n = ll_list_count(&host_list);
    host_plan = calloc(n, sizeof(struct mbd_host *));
    if (host_plan == NULL) {
        LL_ERR("calloc n=%d *hosts failed", n);
        return -1;
    }
    return 0;
}

static int host_has_gpu_count(const struct mbd_host *h,
                              const struct job_data *job)
{
    int n = gpu_ids_count_free(&h->res.gpu);
    LL_DEBUG("job=%ld host=%s count=%d free=%d", job->job_id, h->net.name,
             h->res.gpu.count, n);
    if (n >= job->res.num_gpus)
        return n;
    return 0;
}

static int host_has_gpu_model_and_count(const struct mbd_host *h,
                                        const struct job_data *job)
{
    if (strcmp(h->res.gpu.gpu_model, job->res.gpu_model) != 0)
        return 0;
    int n = gpu_ids_count_free(&h->res.gpu);
    LL_DEBUG("job=%ld host=%s gpu_model=%s count=%d free=%d", job->job_id,
             h->net.name, job->res.gpu_model, h->res.gpu.count, n);
    if (n >= job->res.num_gpus)
        return n;
    return 0;
}

static int host_meets_requirements(struct mbd_host *h, struct job_data *job,
                                   struct pend_diag *diag)
{
    if (!h->candidate)
        return 0;
    if (h->exclusive) {
        diag->exclusive++;
        return 0;
    }
    if ((job->flags & JOB_FLAG_EXCLUSIVE) && h->num_jobs > 0) {
        diag->exclusive++;
        return 0;
    }
    if (h->res.free_cpu < job->res.num_cpus) {
        diag->no_cpus++;
        return 0;
    }
    if (h->res.free_mem_mb < (int64_t) job->res.mem_mb) {
        diag->no_mem++;
        return 0;
    }
    if (h->res.free_storage_mb < (int64_t) job->res.storage_mb) {
        diag->no_storage++;
        return 0;
    }
    if (job->res.num_gpus > 0 && !host_has_gpu_count(h, job)) {
        diag->no_gpus++;
        return 0;
    }
    if (job->res.gpu_model[0] != 0 && !host_has_gpu_model_and_count(h, job)) {
        diag->gpu_model++;
        return 0;
    }
    return 1;
}

static void log_run_hosts(const struct job_data *job)
{
    char buf[LL_BUFSIZ_1K];
    int pos = 0;
    int i;

    for (i = 0; i < job->run_nhosts; i++) {
        int n = snprintf(buf + pos, sizeof(buf) - pos, "%d@%s ",
                         job->res.num_cpus, job->run_hosts[i]->net.name);
        if (n < 0 || pos + n >= (int) sizeof(buf))
            break;
        pos += n;
    }
    LL_INFO("job=%ld run_hosts=%s gpus_per_host=%d", job->job_id, buf,
            job->res.num_gpus);
}

/* one host of --machines in the plan, in the order listed */
static void plan_machine(struct job_data *job, const char *name, int *n,
                         struct pend_diag *diag)
{
    struct mbd_host *h = ll_hash_search(&job->queue->host_hash, name);
    if (h == NULL) {
        diag->not_in_queue++;
        return;
    }
    /* a job logged before hosts listed twice were refused */
    for (int i = 0; i < *n; i++) {
        if (host_plan[i] == h)
            return;
    }
    if (!host_meets_requirements(h, job, diag))
        return;
    host_plan[*n] = h;
    (*n)++;
}

/* Build specific host plan given the job requested machines. The hosts
 * go in the order the user listed them, a group in the order of its
 * members: the first is the head, where a job not on every host runs,
 * and the rank of each host. A host is listed once, see job_alloc(). */
static int build_host_plan_machines(struct job_data *job,
                                    struct pend_diag *diag)
{
    int n = 0;
    int need = job->res.machines.nentries;

    char buf[LL_BUFSIZ_4K];
    char *save;
    ll_strlcpy(buf, job->res.machines_str, sizeof(buf));

    char *tok = strtok_r(buf, " \t,", &save);
    while (tok != NULL) {
        struct mbd_group *g = ll_hash_search(&group_name_hash, tok);
        if (g == NULL) {
            plan_machine(job, tok, &n, diag);
            tok = strtok_r(NULL, " \t,", &save);
            continue;
        }

        char members[LL_BUFSIZ_1K];
        char *msave;
        ll_strlcpy(members, g->members, sizeof(members));
        char *m = strtok_r(members, " \t", &msave);
        while (m != NULL) {
            plan_machine(job, m, &n, diag);
            m = strtok_r(NULL, " \t", &msave);
        }
        tok = strtok_r(NULL, " \t,", &save);
    }

    if (n < need) {
        LL_DEBUG("job=%ld machines: need=%d found=%d", job->job_id, need, n);
        return 0;
    }

    size_t hosts_len = 0;
    for (int i = 0; i < job->res.num_hosts; i++)
        hosts_len +=
            strlen(host_plan[i]->net.name) + 16; /* ":ncpus," overhead */
    if (hosts_len >= LL_BUFSIZ_8K) {
        LL_ERRX("job=%ld hosts string overflow nhosts=%d", job->job_id,
                job->res.num_hosts);
        diag->host_overflow++;
        return 0;
    }

    job->run_nhosts = 0;
    for (int i = 0; i < need; i++) {
        job->run_hosts[i] = host_plan[i];
        job->run_nhosts++;
    }
    assert(job->run_nhosts == need);
    log_run_hosts(job);

    return 1;
}

static int build_host_plan(struct job_data *job, struct pend_diag *diag)
{
    if (build_plan_array() < 0)
        return -1;

    int num_hosts = ll_list_count(&host_list);
    memset(host_plan, 0, num_hosts * sizeof(struct mbd_host *));
    memset(diag, 0, sizeof(*diag));

    // the job asked for specific machines
    if (job->res.machines.nentries > 0) {
        return build_host_plan_machines(job, diag);
    }

    int n = 0;
    struct ll_list_entry *e;
    for (e = host_list.head; e; e = e->next) {
        struct mbd_host *h = (struct mbd_host *) e;

        LL_DEBUG("consider host=%s addr=%s", h->net.name, h->net.addr);

        if (!host_in_queue_group(h, job)) {
            diag->not_in_queue++;
            continue;
        }

        if (!host_meets_requirements(h, job, diag))
            continue;

        host_plan[n] = h;
        ++n;
    }

    if (n < job->res.num_hosts) {
        LL_DEBUG("job=%ld need=%d found=%d hosts", job->job_id,
                 job->res.num_hosts, n);
        return 0;
    }

    qsort(host_plan, n, sizeof(struct mbd_host *), host_plan_cmp);

    /* verify hosts string fits before committing the plan
     * we want to support parallel jobs with up to 200 hosts
     */
    size_t hosts_len = 0;
    for (int i = 0; i < job->res.num_hosts; i++)
        hosts_len +=
            strlen(host_plan[i]->net.name) + 16; /* ":ncpus," overhead */
    if (hosts_len >= LL_BUFSIZ_8K) {
        LL_ERRX("job=%ld hosts string overflow nhosts=%d", job->job_id,
                job->res.num_hosts);
        diag->host_overflow++;
        return 0;
    }

    job->run_nhosts = 0;
    for (int i = 0; i < job->res.num_hosts; i++) {
        job->run_hosts[i] = host_plan[i];
        job->run_nhosts++;
    }
    assert(job->run_nhosts == job->res.num_hosts);
    log_run_hosts(job);

    return 1;
}

static void host_update_resources(const struct job_data *job)
{
    int i;

    for (i = 0; i < job->run_nhosts; i++) {
        struct mbd_host *h = job->run_hosts[i];

        h->res.free_cpu -= job->res.num_cpus;
        h->res.free_mem_mb -= (int64_t) job->res.mem_mb;
        h->res.free_storage_mb -= (int64_t) job->res.storage_mb;
        h->num_jobs++;
        h->num_run++;
        h->num_cpus_used += job->res.num_cpus;

        // host has exhausted its CPU capacity
        if (h->res.free_cpu <= 0)
            h->candidate = 0;

        if (job->flags & JOB_FLAG_EXCLUSIVE)
            h->exclusive = 1;

        // gpu ids were already updated during dispatch to sbd
        int n = gpu_ids_count_free(&h->res.gpu);
        LL_DEBUG("host=%s num_jobs=%d free_cpu=%d free_mem_mb=%ld "
                 "free_storage_mb=%ld free_gpu=%d",
                 h->net.name, h->num_jobs, h->res.free_cpu, h->res.free_mem_mb,
                 h->res.free_storage_mb, n);
    }
}

static int tokens_available(const struct job_data *job)
{
    struct ll_list_entry *e;

    for (e = job->res.tokens.head; e != NULL; e = e->next) {
        struct job_token *t = (struct job_token *) e;
        struct mbd_token_pool *p;

        p = ll_hash_search(&token_pool_name_hash, t->name);
        if (p == NULL) {
            LL_ERRX("job=%ld token pool=%s not found", job->job_id, t->name);
            return 0;
        }
        if (p->free < t->count) {
            LL_DEBUG("no tokens for job=%ld pool=%s need=%d free=%d",
                     job->job_id, t->name, t->count, p->free);
            return 0;
        }
    }
    return 1;
}

/*
 * USER_MAX_CPUS: the CPUs each user's jobs hold in each limited queue,
 * counted from run_jobs_list at the start of a scheduling run, updated
 * as the run dispatches, thrown away at its end. Nothing to keep in
 * step with the many places a job starts or stops holding CPUs.
 * Key uid@queue, value a malloc'd int.
 */
static struct ll_hash user_cpus;

static int job_cpus(const struct job_data *job, int nhosts)
{
    int n = job->res.num_cpus * nhosts;
    return n;
}

static void user_cpus_key(const struct job_data *job, char *key, size_t siz)
{
    snprintf(key, siz, "%u@%s", (unsigned int) job->uid, job->queue->name);
}

static int user_cpus_add(const struct job_data *job, int cpus)
{
    char key[LL_BUFSIZ_256];
    user_cpus_key(job, key, sizeof(key));

    int *n = ll_hash_search(&user_cpus, key);
    if (n == NULL) {
        n = calloc(1, sizeof(int));
        if (n == NULL) {
            LL_ERR("calloc user cpus key=%s failed", key);
            return -1;
        }
        ll_hash_insert(&user_cpus, key, n, 0);
    }
    *n += cpus;
    return 0;
}

static int user_cpus_get(const struct job_data *job)
{
    char key[LL_BUFSIZ_256];
    user_cpus_key(job, key, sizeof(key));

    int *n = ll_hash_search(&user_cpus, key);
    if (n == NULL)
        return 0;
    return *n;
}

/* ll_hash_clear() hands the entry to the cleanup, not the value */
static void user_cpus_free(void *p)
{
    struct ll_hash_entry *ent = p;
    free(ent->value);
}

/* 1 if some queue has USER_MAX_CPUS and the counts are built, 0 if no
 * queue has it, -1 on failure */
static int user_cpus_build(void)
{
    int limited = 0;
    for (struct ll_list_entry *e = queue_list.head; e; e = e->next) {
        struct mbd_queue *q = (struct mbd_queue *) e;
        if (q->user_max_cpus >= 0)
            limited = 1;
    }
    if (!limited)
        return 0;

    if (ll_hash_init(&user_cpus, 0) < 0) {
        LL_ERR("user cpus hash init failed");
        return -1;
    }
    for (struct ll_list_entry *e = run_jobs_list.head; e; e = e->next) {
        struct job_data *job = (struct job_data *) e;
        if (job->queue->user_max_cpus < 0)
            continue;
        if (user_cpus_add(job, job_cpus(job, job->run_nhosts)) < 0) {
            ll_hash_clear(&user_cpus, user_cpus_free);
            return -1;
        }
    }
    return 1;
}

/* the job fits if what its user holds in the queue plus what it asks
 * for stays within the limit */
static int user_cpus_fit(const struct job_data *job)
{
    int max = job->queue->user_max_cpus;
    if (max < 0)
        return 1;

    int held = user_cpus_get(job);
    int want = job_cpus(job, job->res.num_hosts);
    if (held + want > max) {
        LL_DEBUG("job=%ld user=%s queue=%s holds=%d wants=%d "
                 "user_max_cpus=%d",
                 job->job_id, job->user, job->queue->name, held, want, max);
        return 0;
    }
    return 1;
}

void schedule(void)
{
    int free_slots = mark_candidates();
    if (free_slots == 0) {
        LL_DEBUG("no scheduling attempt possible free_slots=%d", free_slots);
        return;
    }

    LL_DEBUG("num_pend_jobs=%d", ll_list_count(&pend_jobs_list));
    if (ll_list_is_empty(&pend_jobs_list))
        return;

    LL_DEBUG("scheduling clusterwide free_slots=%d", free_slots);

    ll_list_sort_buf(&pend_jobs_list, sort_buf, pend_job_cmp);

    /* without the counts a limit cannot be checked: next cycle */
    int limited = user_cpus_build();
    if (limited < 0)
        return;

    struct ll_list_entry *e = pend_jobs_list.head;
    while (e) {
        struct job_data *job = (struct job_data *) e;
        e = e->next;

        LL_DEBUG("is job=%ld ready for scheduling", job->job_id);
        if (!job_is_ready(job)) {
            job->pend_reason = PEND_JOB_NOT_READY;
            continue;
        }

        /* out of time already, sbd would kill it at once */
        if (job_time_expired(job, time(NULL))) {
            job_expire_pending(job);
            continue;
        }

        if (job->queue->state == QUEUE_CLOSED) {
            job->pend_reason = PEND_QUEUE_CLOSED;
            continue;
        }

        if (job->queue->max_jobs >= 0
            && (job->queue->num_run
                + job->queue->num_susp >= job->queue->max_jobs)) {
            job->pend_reason = PEND_QUEUE_JOB_LIMIT;
            continue;
        }

        if (limited && !user_cpus_fit(job)) {
            job->pend_reason = PEND_USER_CPU_LIMIT;
            continue;
        }

        if (!tokens_available(job)) {
            job->pend_reason = PEND_TOKENS;
            continue;
        }

        if (!job_dep_satisfied(job)) {
            job->pend_reason = PEND_DEPEND;
            continue;
        }

        LL_DEBUG("job=%ld is ready for scheduling", job->job_id);
        struct pend_diag diag;
        int n = build_host_plan(job, &diag);
        if (n < 0) {
            LL_ERRX("job=%ld failed to build host plan, trying next cycle",
                    job->job_id);
            break;
        }
        if (n == 0) {
            job->pend_reason = diag_reason(&diag);
            LL_INFO("job=%ld not enough hosts found to build a plan",
                    job->job_id);
            continue;
        }

        job->pend_reason = PEND_NONE;
        if (mbd_dispatch_job(job) < 0) {
            LL_ERRX("job=%ld dispatch failed", job->job_id);
            continue;
        }
        // Clean the dependency of the jobs this job depends upon
        if (job->deps.count > 0)
            job_deps_release(job);

        // update host and queue counters and resources
        host_update_resources(job);
        token_alloc(job);

        job->queue->num_run++;
        job->queue->num_pend--;
        job->queue->num_cpus_used += job->res.num_cpus * job->run_nhosts;
        job->queue->num_hosts_used += job->run_nhosts;
        if (limited && job->queue->user_max_cpus >= 0 &&
            user_cpus_add(job, job_cpus(job, job->run_nhosts)) < 0)
            break;
        /* Decrease the cluster wide available slots, no point on trying
         * to build plans for jobs if there are no slots.
         */
        free_slots -= job->res.num_cpus * job->run_nhosts;

        LL_DEBUG("free_slots=%d queue=%s num_pend=%d num_run=%d num_susp=%d",
                 free_slots, job->queue->name, job->queue->num_pend,
                 job->queue->num_run, job->queue->num_susp);

        if (free_slots <= 0)
            break;
    }

    if (limited)
        ll_hash_clear(&user_cpus, user_cpus_free);

    mbd_assert_counters();
}

void token_alloc(const struct job_data *job)
{
    struct ll_list_entry *e;

    for (e = job->res.tokens.head; e != NULL; e = e->next) {
        struct job_token *t = (struct job_token *) e;
        struct mbd_token_pool *p;

        p = ll_hash_search(&token_pool_name_hash, t->name);
        if (p == NULL) {
            LL_ERRX("job=%ld pool=%s not found", job->job_id, t->name);
            continue;
        }
        p->free -= t->count;
    }
}

void token_pool_release(const struct job_data *job)
{
    struct ll_list_entry *e;

    for (e = job->res.tokens.head; e != NULL; e = e->next) {
        struct job_token *t = (struct job_token *) e;
        struct mbd_token_pool *p;

        p = ll_hash_search(&token_pool_name_hash, t->name);
        if (p == NULL) {
            LL_ERRX("job=%ld pool=%s not found", job->job_id, t->name);
            continue;
        }
        p->free += t->count;
    }
}
