/* Copyright (C) LavaLite Contributors
 * GPL v2
 */

#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <errno.h>
#include <assert.h>

#include "base/lib/auth.h"
#include "batch/lib/wire.h"
#include "batch/mbd/mbd.h"

static int job_all_sbd_up(const struct job_data *job)
{
    if (!job_every_host(job)) {
        if (job->run_hosts[0]->sbd_chan < 0)
            return 0;
        return 1;
    }

    for (int i = 0; i < job->run_nhosts; i++) {
        /* a finished rank is accounted for, its sbd may be down */
        if (job->ranks[i].end != RANK_END_NONE)
            continue;
        if (job->run_hosts[i]->sbd_chan < 0)
            return 0;
    }

    return 1;
}

static void job_data_to_wire(const struct job_data *job,
                             struct wire_job_info *w)
{
    memset(w, 0, sizeof(*w));
    w->job_id = job->job_id;
    w->array_id = job->array_id;
    w->array_index = job->array_index;
    w->uid = (uint32_t) job->uid;
    w->pid = job->pid;
    w->state = job->state;
    /*
     * ORPHAN is a reporting state too: the job keeps its real state
     * underneath, frozen on orphan_jobs_list, see replay_mark_orphans().
     */
    if (job->list_id == JOB_LIST_ORPHAN)
        w->state = JOB_ORPHAN;
    /*
     * UNKNOWN is a public/reporting state. Internally the job keeps its last
     * lifecycle state. If the execution host is disconnected, clients cannot
     * know whether the process is still running, suspended, or gone.
     */
    if ((w->state == JOB_RUNNING || w->state == JOB_SUSPENDED)
        && !job_all_sbd_up(job))
        w->state = JOB_UNKNOWN;
    /*
     * ENDING is a reporting state too: a job on every host that mbd
     * decided ends, waiting for every host to report its finish.
     */
    if (w->state == JOB_RUNNING && job->ending != END_NONE)
        w->state = JOB_ENDING;
    w->exit_status = job->exit_status;
    w->priority = job->priority;
    w->pend_reason = job->pend_reason;
    w->submit_time = (int64_t) job->submit_time;
    w->dispatch_time = (int64_t) job->dispatch_time;
    w->end_time = (int64_t) job->end_time;
    w->susp_time = (int64_t) job->susp_time;

    ll_strlcpy(w->name, job->name, sizeof(w->name));
    ll_strlcpy(w->queue, job->queue->name, sizeof(w->queue));

    for (int i = 0; i < job->run_nhosts; i++) {
        char entry[MAXHOSTNAMELEN + LL_BUFSIZ_64];

        if (i > 0)
            ll_strlcat(w->run_hosts, " ", sizeof(w->run_hosts));
        snprintf(entry, sizeof(entry), "%d@%s", job->res.num_cpus,
                 job->run_hosts[i]->net.name);
        ll_strlcat(w->run_hosts, entry, sizeof(w->run_hosts));
    }
}

/*
 * Append matching jobs from list into dst starting at dst[count].
 * Returns updated count.
 */
static int collect_list(struct ll_list *list, struct wire_job_info *dst,
                        int count, uid_t uid, int all)
{
    for (struct ll_list_entry *e = list->head; e != NULL; e = e->next) {
        struct job_data *job = (struct job_data *) e;

        if (!all && job->uid != uid)
            continue;
        job_data_to_wire(job, &dst[count]);
        count++;
    }
    return count;
}
/*
 * Collect hash keys into a freshly allocated char* array.
 * Returns number of entries; *out is NULL if hash is empty.
 * Pointers into hash keys — caller must not free the strings.
 */
static int hash_keys_dup(struct ll_hash *h, char ***out)
{
    int n = ll_hash_count(h);
    *out = NULL;
    if (n == 0)
        return 0;
    *out = calloc(n, sizeof(char *));
    if (*out == NULL)
        return -1;
    struct ll_hash_iter it;
    struct ll_hash_entry *e;
    int i = 0;
    ll_hash_iter_init(&it, h);
    while ((e = ll_hash_iter_next(&it)) != NULL)
        (*out)[i++] = e->key;
    return n;
}

/*
 * Collect every element of array_id into dst[count..]. The head is
 * always retained in job_id_hash while elements are outstanding (see
 * events_rebuild()), and element job_ids are contiguous from the head
 * by construction (see the assert in job_register()'s array loop), so
 * each element is resolved directly via job_find() instead of
 * scanning every job on every list.
 */
static int maybe_collect_array(int64_t array_id, struct wire_job_info *dst,
                               int count, uid_t uid, int all)
{
    struct job_data *head = job_find(array_id);
    /* head->array_id == head->job_id only for the actual head -- any
     * other array element carries a nonzero array_id too, pointing
     * at the head, so array_id alone can't tell "ordinary job" from
     * "array element that isn't the head". */
    if (head == NULL || head->array_id != head->job_id)
        return count;

    int64_t job_id = head->job_id;

    for (int32_t index = head->array_start; index <= head->array_end;
         index += head->array_stride, job_id++) {
        struct job_data *job = job_find(job_id);
        if (job == NULL)
            continue; /* shouldn't happen -- head retention guarantees this */

        if (!all && job->uid != uid)
            continue;

        job_data_to_wire(job, &dst[count]);
        count++;
    }

    return count;
}

static int jobs_info_ref(int chan_id, const struct protocol_header *hdr,
                         const struct wire_job_query *req)
{
    int n = 0;
    int all = is_manager(hdr->uid);
    uid_t uid = hdr->uid;

    int ntotal = ll_list_count(&pend_jobs_list) +
                 ll_list_count(&run_jobs_list) +
                 ll_list_count(&finish_jobs_list) +
                 ll_list_count(&orphan_jobs_list);

    if (ntotal == 0)
        ntotal = 1;
    struct wire_job_info *jobs = calloc(ntotal, sizeof(struct wire_job_info));
    if (jobs == NULL) {
        LL_ERR("calloc failed");
        return -1;
    }

    /*
     * Explicit array element: N[m].
     */
    if (req->array_id != 0) {
        struct job_data *job = job_find_array(req->array_id, req->array_index);

        if (job == NULL) {
            free(jobs);
            return enqueue_header(chan_id, BATCH_JOB_INFO_ACK, ESRCH);
        }

        if (!all && job->uid != uid) {
            free(jobs);
            return enqueue_header(chan_id, BATCH_JOB_INFO_ACK, EPERM);
        }

        job_data_to_wire(job, &jobs[0]);
        n = 1;

        /*
         * Numeric reference: N.
         *
         * First interpret N as an array_id.  This does not depend on
         * the first array element still being present in memory.
         * If no array exists, interpret N as an ordinary job_id.
         */
    } else {
        n = maybe_collect_array(req->job_id, jobs, 0, uid, all);

        if (n == 0) {
            struct job_data *job = job_find(req->job_id);

            if (job == NULL) {
                free(jobs);
                return enqueue_header(chan_id, BATCH_JOB_INFO_ACK, ESRCH);
            }

            if (!all && job->uid != uid) {
                free(jobs);
                return enqueue_header(chan_id, BATCH_JOB_INFO_ACK, EPERM);
            }

            job_data_to_wire(job, &jobs[0]);
            n = 1;
        }
    }

    struct wire_job_info_array reply = {.njobs = n, .jobs = jobs};

    size_t siz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_job_info_array, &reply);

    struct protocol_header rep_hdr;
    init_protocol_header(&rep_hdr);
    rep_hdr.operation = BATCH_JOB_INFO_ACK;
    rep_hdr.status = MBD_OK;

    if (enqueue_payload(chan_id, &rep_hdr, &reply, siz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_job_info_array) <
        0) {
        LL_ERR("enqueue_payload failed");
        free(jobs);
        return -1;
    }

    free(jobs);
    return 0;
}

static int jobs_info_list(int chan_id, const struct protocol_header *hdr,
                          const struct wire_job_query *req)
{
    int n = 0;
    int all = 0;
    uid_t uid = 0;

    if (is_manager(hdr->uid))
        all = 1;
    else
        uid = hdr->uid;

    int ntotal = ll_list_count(&pend_jobs_list) +
                 ll_list_count(&run_jobs_list) +
                 ll_list_count(&finish_jobs_list) +
                 ll_list_count(&orphan_jobs_list);

    struct wire_job_info *jobs = NULL;

    if (ntotal > 0) {
        jobs = calloc(ntotal, sizeof(struct wire_job_info));
        if (jobs == NULL) {
            LL_ERR("calloc failed");
            return -1;
        }

        /* orphans are live jobs and an alarm: always listed */
        if (req->flags == 0) {
            n = collect_list(&pend_jobs_list, jobs, n, uid, all);
            n = collect_list(&run_jobs_list, jobs, n, uid, all);
            n = collect_list(&orphan_jobs_list, jobs, n, uid, all);
        } else {
            if (req->flags & LLB_JOB_PEND)
                n = collect_list(&pend_jobs_list, jobs, n, uid, all);

            if (req->flags & LLB_JOB_RUN)
                n = collect_list(&run_jobs_list, jobs, n, uid, all);

            if (req->flags & (LLB_JOB_PEND | LLB_JOB_RUN))
                n = collect_list(&orphan_jobs_list, jobs, n, uid, all);

            if (req->flags & LLB_JOB_DONE)
                n = collect_list(&finish_jobs_list, jobs, n, uid, all);
        }
    }

    struct wire_job_info_array reply = {.njobs = n, .jobs = jobs};

    size_t siz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_job_info_array, &reply);

    struct protocol_header rep_hdr;
    init_protocol_header(&rep_hdr);
    rep_hdr.operation = BATCH_JOB_INFO_ACK;
    rep_hdr.status = MBD_OK;

    if (enqueue_payload(chan_id, &rep_hdr, &reply, siz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_job_info_array) <
        0) {
        LL_ERR("enqueue_payload failed");
        free(jobs);
        return -1;
    }

    free(jobs);
    return 0;
}

int jobs_info(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    int rc;
    struct wire_job_query req;

    memset(&req, 0, sizeof(req));

    if (!xdr_wire_job_query(xdrs, &req)) {
        LL_ERRX("xdr_wire_job_query failed chan_id=%d", chan_id);
        return -1;
    }

    if (req.job_id != -1 || req.array_id != 0) {
        rc = jobs_info_ref(chan_id, hdr, &req);
        if (rc < 0)
            LL_ERRX("jobs_info_ref failed chan_id=%d", chan_id);
        return rc;
    }

    rc = jobs_info_list(chan_id, hdr, &req);
    if (rc < 0)
        LL_ERRX("jobs_info_list failed chan_id=%d", chan_id);

    return rc;
}

/* -----------------------------------------------------------
 * queue info
 * ----------------------------------------------------------- */
int queues_info(XDR *xdrs, int chan_id)
{
    (void) xdrs;

    int nqueues = ll_list_count(&queue_list);
    struct wire_queue_info *queues =
        calloc(nqueues, sizeof(struct wire_queue_info));
    if (queues == NULL) {
        LL_ERR("queue_info: calloc failed");
        return -1;
    }

    int i = 0;
    for (struct ll_list_entry *e = queue_list.head; e != NULL; e = e->next) {
        struct mbd_queue *q = (struct mbd_queue *) e;

        ll_strlcpy(queues[i].name, q->name, sizeof(queues[i].name));
        ll_strlcpy(queues[i].description, q->description,
                   sizeof(queues[i].description));
        queues[i].status = q->state;
        queues[i].priority = q->priority;
        queues[i].max_jobs = q->max_jobs;
        queues[i].user_max_cpus = q->user_max_cpus;
        queues[i].num_jobs = q->num_jobs;
        queues[i].num_pend = q->num_pend;
        queues[i].num_run = q->num_run;
        queues[i].num_susp = q->num_susp;
        queues[i].num_held = q->num_held;
        queues[i].num_cpus_used = q->num_cpus_used;
        queues[i].num_hosts_used = q->num_hosts_used;

        queues[i].num_hosts = hash_keys_dup(&q->host_hash, &queues[i].hosts);
        queues[i].num_users = hash_keys_dup(&q->user_hash, &queues[i].users);
        if (queues[i].num_hosts < 0 || queues[i].num_users < 0) {
            LL_ERR("hash_keys_dup failed num_hosts=%d num_users=%d",
                   queues[i].num_hosts, queues[i].num_users);
            goto fail;
        }
        i++;
    }

    struct wire_queue_info_array reply;
    reply.nqueues = nqueues;
    reply.queues = queues;

    size_t siz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_queue_info_array, &reply);

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_QUEUE_INFO_ACK;
    hdr.status = MBD_OK;

    if (enqueue_payload(chan_id, &hdr, &reply, siz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_queue_info_array) <
        0) {
        LL_ERR("queue_info: enqueue_payload failed");
        goto fail;
    }

    for (int j = 0; j < nqueues; j++) {
        free(queues[j].hosts);
        free(queues[j].users);
    }
    free(queues);
    return 0;

fail:
    for (int j = 0; j < nqueues; j++) {
        free(queues[j].hosts);
        free(queues[j].users);
    }
    free(queues);
    return -1;
}

/* -----------------------------------------------------------
 * host group info
 * ----------------------------------------------------------- */
int host_group_info(XDR *xdrs, int chan_id)
{
    (void) xdrs;

    int ngroups = ll_list_count(&group_list);
    struct wire_group_info *groups =
        calloc(ngroups, sizeof(struct wire_group_info));
    if (groups == NULL) {
        LL_ERR("host_group_info: calloc failed");
        return -1;
    }

    int i = 0;
    for (struct ll_list_entry *e = group_list.head; e != NULL; e = e->next) {
        struct mbd_group *g = (struct mbd_group *) e;

        ll_strlcpy(groups[i].name, g->name, sizeof(groups[i].name));
        ll_strlcpy(groups[i].members, g->members, sizeof(groups[i].members));
        groups[i].num_members = g->num_members;
        i++;
    }

    struct wire_group_info_array reply;
    reply.ngroups = ngroups;
    reply.groups = groups;

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_GROUP_INFO_ACK;
    hdr.status = MBD_OK;

    size_t siz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_group_info_array, &reply);

    if (enqueue_payload(chan_id, &hdr, &reply, siz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_group_info_array) <
        0) {
        LL_ERR("host_group_info: enqueue_payload failed");
        free(groups);
        return -1;
    }

    free(groups);
    return 0;
}

/* -----------------------------------------------------------
 * host info
 * ----------------------------------------------------------- */
int hosts_info(XDR *xdrs, int chan_id)
{
    (void) xdrs;

    int nhosts = ll_list_count(&host_list);
    struct wire_host_info *hosts =
        calloc(nhosts ? nhosts : 1, sizeof(struct wire_host_info));
    if (hosts == NULL) {
        LL_ERR("host_info: calloc failed");
        return -1;
    }

    int i = 0;
    for (struct ll_list_entry *e = host_list.head; e != NULL; e = e->next) {
        struct mbd_host *h = (struct mbd_host *) e;

        ll_strlcpy(hosts[i].name, h->net.name, sizeof(hosts[i].name));
        hosts[i].state = h->state;
        hosts[i].total_cpu = h->res.total_cpu;
        hosts[i].free_cpu = h->res.free_cpu;
        hosts[i].total_gpu = h->res.gpu.count;
        hosts[i].free_gpu = gpu_ids_count_free(&h->res.gpu);
        hosts[i].total_mem_mb = h->res.total_mem_mb;
        hosts[i].free_mem_mb = h->res.free_mem_mb;
        hosts[i].total_storage_mb = h->res.total_storage_mb;
        hosts[i].free_storage_mb = h->res.free_storage_mb;
        hosts[i].num_jobs = h->num_jobs;
        hosts[i].num_run = h->num_run;
        hosts[i].num_susp = h->num_susp;

        ll_strlcpy(hosts[i].gpu_model, h->res.gpu.gpu_model,
                   sizeof(hosts[i].gpu_model));
        ll_strlcpy(hosts[i].gpu_ids, h->res.gpu.gpu_ids,
                   sizeof(hosts[i].gpu_ids));

        i++;
    }

    struct wire_host_info_array reply;
    reply.nhosts = nhosts;
    reply.hosts = hosts;

    size_t siz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_host_info_array, &reply);

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_HOST_INFO_ACK;
    hdr.status = MBD_OK;

    if (enqueue_payload(chan_id, &hdr, &reply, siz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_host_info_array) <
        0) {
        LL_ERR("host_info: enqueue_payload failed");
        free(hosts);
        return -1;
    }

    free(hosts);
    return 0;
}

int tokens_info(XDR *xdrs, int chan_id)
{
    (void) xdrs;

    struct ll_list_entry *e;
    int n = 0;

    for (e = token_pool_list.head; e != NULL; e = e->next)
        n++;

    struct wire_token_info_array w;
    w.ntokens = n;
    w.tokens = calloc(n, sizeof(struct wire_token_info));
    if (w.tokens == NULL) {
        LL_ERR("calloc failed n=%d", n);
        enqueue_header(chan_id, BATCH_TOKEN_INFO_ACK, errno);
        return -1;
    }

    int i = 0;
    for (e = token_pool_list.head; e != NULL; e = e->next) {
        struct mbd_token_pool *t = (struct mbd_token_pool *) e;

        ll_strlcpy(w.tokens[i].name, t->name, sizeof(w.tokens[i].name));
        w.tokens[i].total = t->total;
        w.tokens[i].free = t->free;
        i++;
    }

    struct protocol_header hdr;
    init_protocol_header(&hdr);
    hdr.operation = BATCH_TOKEN_INFO_ACK;
    hdr.status = MBD_OK;

    size_t bufsz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_token_info_array, &w);

    int rc =
        enqueue_payload(chan_id, &hdr, &w, bufsz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_token_info_array);
    if (rc < 0) {
        LL_ERRX("enqueue_payload sized=%zu failed", bufsz);
        free(w.tokens);
        return -1;
    }

    free(w.tokens);

    return 0;
}
/* -----------------------------------------------------------
 * queue admin (open/close)
 * ----------------------------------------------------------- */
int queue_admin(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_queue_admin req;
    struct mbd_queue *q;

    memset(&req, 0, sizeof(req));
    if (!xdr_wire_queue_admin(xdrs, &req)) {
        LL_ERR("queue_admin: xdr decode failed chan_id=%d", chan_id);
        return enqueue_header(chan_id, BATCH_QUEUE_ADMIN_ACK, EPROTO);
    }

    LL_DEBUG("enter queue=%s uid=%u", req.name, hdr->uid);

    if (!is_manager(hdr->uid)) {
        LL_ERR("queue_admin: uid=%u not a manager", hdr->uid);
        return enqueue_header(chan_id, BATCH_QUEUE_ADMIN_ACK, EPERM);
    }

    q = ll_hash_search(&queue_name_hash, req.name);
    if (q == NULL) {
        LL_ERR("queue_admin: queue=%s not found", req.name);
        return enqueue_header(chan_id, BATCH_QUEUE_ADMIN_ACK, ESRCH);
    }

    q->state = req.op;
    LL_INFO("queue=%s set to %s by uid=%u", q->name,
            req.op == QUEUE_CLOSED ? "closed" : "open", hdr->uid);

    queue_state_write(q);

    return enqueue_header(chan_id, BATCH_QUEUE_ADMIN_ACK, 0);
}

int host_admin(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_host_admin req;
    struct mbd_host *h;

    memset(&req, 0, sizeof(req));
    if (!xdr_wire_host_admin(xdrs, &req)) {
        LL_ERR("host_admin: xdr decode failed chan_id=%d", chan_id);
        return enqueue_header(chan_id, BATCH_HOST_ADMIN_ACK, EPROTO);
    }

    LL_DEBUG("enter host=%s uid=%u", req.name, hdr->uid);

    if (!is_manager(hdr->uid)) {
        LL_ERR("host_admin: uid=%u not a manager", hdr->uid);
        return enqueue_header(chan_id, BATCH_HOST_ADMIN_ACK, EPERM);
    }

    h = ll_hash_search(&host_name_hash, req.name);
    if (h == NULL) {
        LL_ERR("host_admin: host=%s not found", req.name);
        return enqueue_header(chan_id, BATCH_HOST_ADMIN_ACK, EINVAL);
    }

    if (req.op == HOST_CLOSED)
        h->state |= HOST_CLOSED;
    else
        h->state &= ~HOST_CLOSED;

    host_state_write(h);
    LL_INFO("host=%s set to %s by uid=%u", h->net.name,
            req.op == HOST_CLOSED ? "closed" : "open", hdr->uid);

    return enqueue_header(chan_id, BATCH_HOST_ADMIN_ACK, 0);
}

int service_start(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_svc_start req;

    memset(&req, 0, sizeof(req));
    if (!xdr_wire_svc_start(xdrs, &req)) {
        LL_ERR("service_start: xdr decode failed chan_id=%d", chan_id);
        return enqueue_header(chan_id, BATCH_SERVICE_START_ACK, EPROTO);
    }

    LL_DEBUG("enter service=%s uid=%u", req.name, hdr->uid);

    int err = service_start_instance(hdr, chan_id, &req);
    if (err != 0) {
        LL_INFO("service_start: name=%s uid=%u failed err=%d",
                req.name, hdr->uid, err);
        return enqueue_header(chan_id, BATCH_SERVICE_START_ACK, err);
    }

    return 0;
}

int services_info(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    (void) xdrs;

    int all = is_manager(hdr->uid);
    uid_t uid = hdr->uid;

    struct wire_svc_info *svc = NULL;
    int n = service_collect_info(uid, all, &svc);
    if (n < 0) {
        LL_ERR("service_collect_info failed");
        return enqueue_header(chan_id, BATCH_SERVICE_INFO_ACK, errno);
    }

    struct wire_svc_info_array reply;
    reply.nsvc = n;
    reply.svc = svc;

    struct protocol_header rep_hdr;
    init_protocol_header(&rep_hdr);
    rep_hdr.operation = BATCH_SERVICE_INFO_ACK;
    rep_hdr.status = MBD_OK;

    size_t siz = PACKET_HEADER_SIZE
        + xdr_sizeof((xdrproc_t)xdr_wire_svc_info_array, &reply);

    if (enqueue_payload(chan_id, &rep_hdr, &reply, siz,
                        (bool_t(*)(XDR *, void *)) xdr_wire_svc_info_array) <
        0) {
        LL_ERR("enqueue_payload failed");
        for (int i = 0; i < n; i++)
            free(svc[i].instances);
        free(svc);
        return -1;
    }

    for (int i = 0; i < n; i++)
        free(svc[i].instances);
    free(svc);

    return 0;
}

int service_delete(XDR *xdrs, int chan_id, const struct protocol_header *hdr)
{
    struct wire_svc_delete req;

    memset(&req, 0, sizeof(req));
    if (!xdr_wire_svc_delete(xdrs, &req)) {
        LL_ERR("xdr decode failed chan_id=%d", chan_id);
        return enqueue_header(chan_id, BATCH_SERVICE_DELETE_ACK, EPROTO);
    }

    LL_INFO("service instance job=%ld endpoint=%s:%d deleted by uid=%u",
            req.job_id, req.host, req.port, hdr->uid);

    int err = service_delete_instance(hdr->uid, req.job_id, req.host,
                                      req.port);
    if (err != 0) {
        LL_INFO("job=%ld endpoint=%s:%d uid=%u failed err=%d",
                req.job_id, req.host, req.port, hdr->uid, err);
        return enqueue_header(chan_id, BATCH_SERVICE_DELETE_ACK, err);
    }

    int rc = enqueue_header(chan_id, BATCH_SERVICE_DELETE_ACK, MBD_OK);
    if (rc != MBD_OK) {
        LL_ERRX("enqueue_header BATCH_SERVICE_DELETE_ACK failed chan=%d", chan_id);
        return -1;
    }

    return 0;
}
