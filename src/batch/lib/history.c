/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <dirent.h>
#include <limits.h>
#include <pwd.h>
#include <unistd.h>

#include "llbatch.h"
#include "batch/lib/log.h"
#include "base/lib/ll.conf.h"
#include "base/lib/ll.bufsiz.h"
#include "base/lib/ll.hash.h"

#define HIST_JOB_BUCKETS 10

struct job_hist {
    int64_t job_id;
    int64_t array_id;
    int32_t array_index;
    uid_t uid;
    int all;
    struct job_hist_info *jobs;
    int32_t num_jobs;
    int32_t max_jobs;
    /*
     * job_id -> index into jobs[]. Stores the index, not a pointer:
     * jobs[] is realloc()'d as it grows, so a stored pointer would
     * dangle the next time the block moves. An index stays valid
     * regardless of where the array currently lives.
     */
    struct ll_hash job_hash;
};

static char *hist_strdup(const char *s)
{
    if (s == NULL)
        s = "";
    return strdup(s);
}

static char *hist_trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t')
        s++;

    e = s + strlen(s);
    while (e > s) {
        if (e[-1] != ' ' && e[-1] != '\t' && e[-1] != '\r' && e[-1] != '\n')
            break;
        e--;
    }
    *e = 0;

    return s;
}

/* -----------------------------------------------------------------------
 * job_event array
 * ----------------------------------------------------------------------- */

static void event_free(struct job_event *e)
{
    free(e->from_queue);
    free(e->to_queue);
    free(e->run_hosts);
    free(e->gpu_assigned);
}

static struct job_event *event_add(struct job_hist_info *j)
{
    struct job_event *n;

    n = realloc(j->events, (j->num_events + 1) * sizeof(struct job_event));
    if (n == NULL)
        return NULL;

    j->events = n;
    memset(&j->events[j->num_events], 0, sizeof(struct job_event));
    j->num_events++;

    return &j->events[j->num_events - 1];
}

/* -----------------------------------------------------------------------
 * job_hist_info
 * ----------------------------------------------------------------------- */

/*
 * llb_free_hist_entry - free one job_hist_info's owned fields (strings,
 * events[]) without touching the entry struct or the array it lives in.
 * Use this when discarding a single entry out of an array still owned
 * by the caller (e.g. filtering jobs[] in place); use
 * llb_free_hist_info() when releasing the whole array at once.
 */
void llb_free_hist_entry(struct job_hist_info *j)
{
    int32_t i;

    free(j->username);
    free(j->name);
    free(j->queue);
    free(j->project);
    free(j->submit_host);
    free(j->machines);
    free(j->cwd);
    free(j->command);
    free(j->depend_cond);
    free(j->in_file);
    free(j->out_file);
    free(j->err_file);
    free(j->comment);
    free(j->gpu_model);
    free(j->tokenpool);

    for (i = 0; i < j->num_events; i++)
        event_free(&j->events[i]);

    free(j->events);
}

void llb_free_hist_info(struct job_hist_info *jobs, int32_t num_jobs)
{
    int32_t i;

    if (jobs == NULL)
        return;

    for (i = 0; i < num_jobs; i++)
        llb_free_hist_entry(&jobs[i]);

    free(jobs);
}

static struct job_hist_info *hist_find(struct job_hist *jh, int64_t job_id)
{
    char key[32];
    void *v;

    snprintf(key, sizeof(key), "%ld", job_id);

    v = ll_hash_search(&jh->job_hash, key);
    if (v == NULL)
        return NULL;

    /* stored as idx+1 so a real index of 0 is never confused with
     * ll_hash_search()'s NULL "not found" return */
    return &jh->jobs[(intptr_t) v - 1];
}

/* -----------------------------------------------------------------------
 * Submit sidecar
 *
 * Field ownership:
 *   JOB_NEW event owns: username, name, queue, project
 *   sidecar owns:       command, cwd, in_file, out_file, err_file, comment
 * ----------------------------------------------------------------------- */

static int hist_job_sidecar_path(char *path, size_t size, int64_t job_id,
                                 const char *file)
{
    int n;

    n = snprintf(path, size, "%s/mbd/jobs/%d/%ld/%s",
                 ll_params[LL_STATE_DIR].val, (int) (job_id % HIST_JOB_BUCKETS),
                 job_id, file);
    if (n < 0 || n >= (int) size)
        return -1;

    return 0;
}

static void hist_apply_submit_field(struct job_hist_info *j, const char *key,
                                    const char *val)
{
    if (strcasecmp(key, "command") == 0 && j->command == NULL) {
        j->command = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "cwd") == 0 && j->cwd == NULL) {
        j->cwd = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "submit_host") == 0 && j->submit_host == NULL) {
        j->submit_host = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "machines") == 0 && j->machines == NULL) {
        j->machines = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "depend_cond") == 0 && j->depend_cond == NULL) {
        j->depend_cond = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "in_file") == 0 && j->in_file == NULL) {
        j->in_file = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "out_file") == 0 && j->out_file == NULL) {
        j->out_file = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "err_file") == 0 && j->err_file == NULL) {
        j->err_file = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "comment") == 0 && j->comment == NULL) {
        j->comment = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "gpu_model") == 0 && j->gpu_model == NULL) {
        j->gpu_model = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "tokenpool") == 0 && j->tokenpool == NULL) {
        j->tokenpool = hist_strdup(val);
        return;
    }
    if (strcasecmp(key, "begin_time") == 0 && j->begin_time == 0) {
        j->begin_time = (time_t) strtoll(val, NULL, 10);
        return;
    }
    if (strcasecmp(key, "term_time") == 0 && j->term_time == 0) {
        j->term_time = (time_t) strtoll(val, NULL, 10);
        return;
    }
}

static void hist_load_sidecar(struct job_hist_info *j, const char *file)
{
    char path[PATH_MAX];
    char line[4096];
    FILE *fp;
    char *eq, *key, *val;

    if (hist_job_sidecar_path(path, sizeof(path), j->job_id, file) < 0)
        return;

    fp = fopen(path, "r");
    if (fp == NULL)
        return;

    while (fgets(line, sizeof(line), fp) != NULL) {
        eq = strchr(line, '=');
        if (eq == NULL)
            continue;
        *eq = 0;
        key = hist_trim(line);
        val = hist_trim(eq + 1);
        hist_apply_submit_field(j, key, val);
    }

    fclose(fp);
}

static void hist_load_usage_sidecar(struct job_hist_info *j)
{
    char path[PATH_MAX];
    char line[256];
    FILE *fp;
    char *eq, *key, *val;

    if (hist_job_sidecar_path(path, sizeof(path), j->job_id, "usage") < 0)
        return;

    fp = fopen(path, "r");
    if (fp == NULL)
        return;

    while (fgets(line, sizeof(line), fp) != NULL) {
        eq = strchr(line, '=');
        if (eq == NULL)
            continue;
        *eq = 0;
        key = hist_trim(line);
        val = hist_trim(eq + 1);

        if (strcasecmp(key, "mem_mb") == 0)
            j->usage.mem_mb = (uint64_t) strtoull(val, NULL, 10);
        else if (strcasecmp(key, "swap_mb") == 0)
            j->usage.swap_mb = (uint64_t) strtoull(val, NULL, 10);
        else if (strcasecmp(key, "cpu_time") == 0)
            j->usage.cpu_time = atof(val);
    }

    fclose(fp);
}

/* -----------------------------------------------------------------------
 * hist_add
 * ----------------------------------------------------------------------- */

static struct job_hist_info *hist_add(struct job_hist *jh,
                                      const struct log_job_new *e)
{
    struct job_hist_info *n;
    struct job_hist_info *j;
    char key[32];

    if (jh->num_jobs == jh->max_jobs) {
        int32_t new_max;

        if (jh->max_jobs == 0)
            new_max = 1024;
        else
            new_max = jh->max_jobs * 2;

        n = realloc(jh->jobs, new_max * sizeof(struct job_hist_info));
        if (n == NULL)
            return NULL;

        jh->jobs = n;
        memset(&jh->jobs[jh->max_jobs], 0, 64 * sizeof(struct job_hist_info));
        jh->max_jobs = new_max;
    }

    j = &jh->jobs[jh->num_jobs];
    memset(j, 0, sizeof(*j));

    j->job_id = e->job_id;
    j->array_id = e->array_id;
    j->array_index = e->array_index;
    j->array_start = e->array_start;
    j->array_end = e->array_end;
    j->array_stride = e->array_stride;
    j->uid = e->uid;
    j->state = e->state;
    j->priority = e->priority;
    j->submit_time = e->submit_time;
    j->run_limit = e->run_limit;
    j->num_cpus = e->num_cpu;
    j->num_hosts = e->num_hosts;
    j->num_gpus = e->num_gpus;
    j->mem_mb = e->mem_mb;
    j->storage_mb = e->storage_mb;

    j->username = hist_strdup(e->username);
    j->name = hist_strdup(e->job_name);
    j->queue = hist_strdup(e->queue);
    j->project = hist_strdup(e->project_name);

    if (j->username == NULL || j->name == NULL || j->queue == NULL ||
        j->project == NULL) {
        llb_free_hist_entry(j);
        memset(j, 0, sizeof(*j));
        return NULL;
    }

    hist_load_sidecar(j, "submit");
    hist_load_usage_sidecar(j);

    snprintf(key, sizeof(key), "%ld", e->job_id);
    /* idx+1, see hist_find()'s comment on the NULL/index-0 clash */
    ll_hash_insert(&jh->job_hash, key, (void *) (intptr_t) (jh->num_jobs + 1),
                   0);

    jh->num_jobs++;

    return j;
}

/* -----------------------------------------------------------------------
 * Event handlers.
 *
 * Events for a job that survives multiple compactions repeat identically
 * across archives -- same type, same timestamp. The handlers are
 * idempotent: applying the same event twice has no visible effect.
 * ----------------------------------------------------------------------- */

/* -----------------------------------------------------------------------
 * Admin check: caller is root or the configured mbd user.
 * Called after ll_init() so ll_params is valid.
 *
 * Exported (not static) because bhist.c needs it too, to gate the
 * -u/--user flag: only admin may pull another user's history.
 * ----------------------------------------------------------------------- */

int llb_caller_is_admin(void)
{
    const char *mbd_user;
    struct passwd *pw;

    if (getuid() == 0)
        return 1;

    mbd_user = ll_params[LL_MBD_USER].val;
    if (mbd_user == NULL || mbd_user[0] == '\0') {
        return 0;
    }
    pw = getpwnam(mbd_user);
    if (pw == NULL)
        return 0;

    if (getuid() == pw->pw_uid)
        return 1;

    return 0;
}

/*
 * Two independent filters, both must pass:
 *
 *   - job_id filter:   applies only if jh->job_id was specified (> 0)
 *   - ownership filter: applies only to non-admin callers (jh->all == 0)
 *
 * A specific job_id does NOT bypass the ownership check for a non-admin
 * caller -- otherwise any user could read any other user's job detail
 * just by guessing/knowing a job_id.
 */

static int hist_match_new(struct job_hist *jh, const struct log_job_new *e)
{
    /*
     * Explicit array element: N[m].
     */
    if (jh->array_id != 0) {
        if (e->array_id != jh->array_id || e->array_index != jh->array_index)
            return 0;

        if (!jh->all && e->uid != jh->uid)
            return 0;

        return 1;
    }

    /*
     * Numeric reference N:
     * ordinary job -> job_id == N
     * job array    -> array_id == N
     */
    if (jh->job_id > 0) {
        if (e->job_id != jh->job_id && e->array_id != jh->job_id)
            return 0;

        if (!jh->all && e->uid != jh->uid)
            return 0;

        return 1;
    }

    if (jh->all)
        return 1;

    return e->uid == jh->uid;
}

static int hist_event_exists(struct job_hist_info *j, int32_t type,
                             time_t event_time)
{
    int32_t i;

    for (i = 0; i < j->num_events; i++) {
        if (j->events[i].type == type && j->events[i].event_time == event_time)
            return 1;
    }

    return 0;
}

static void hist_apply_new(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_new e;
    struct job_hist_info *j;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_new(rec, &e) < 0)
        return;

    if (!hist_match_new(jh, &e))
        return;

    j = hist_find(jh, e.job_id);
    if (j != NULL) {
        /* repeated JOB_NEW from compact checkpoint -- only update
         * state if job hasn't progressed beyond pending/held yet
         */
        if (j->state == JOB_PENDING || j->state == JOB_HELD)
            j->state = e.state;
        j->submit_time = e.submit_time;
        return;
    }

    hist_add(jh, &e);
}

static void hist_apply_start(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_start e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_start(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_START, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    j->state = JOB_RUNNING;
    ev->type = EVENT_JOB_START;
    ev->event_time = rec->event_time;
    ev->state = JOB_RUNNING;
    ev->run_hosts = hist_strdup(e.run_hosts);
    ev->gpu_assigned = hist_strdup(e.gpu_assigned);
}

/* the same rank record read twice, from an archive and from the
 * manifest compaction rewrote: two hosts can share the second */
static int hist_rank_event_exists(struct job_hist_info *j, int32_t type,
                                  time_t event_time, int32_t rank)
{
    for (int32_t i = 0; i < j->num_events; i++) {
        const struct job_event *ev = &j->events[i];
        if (ev->type != type)
            continue;
        if (ev->event_time != event_time)
            continue;
        if (ev->rank != rank)
            continue;
        return 1;
    }

    return 0;
}

static void hist_apply_rank_fork(struct job_hist *jh,
                                 const struct event_rec *rec)
{
    struct log_job_rank_fork e;
    memset(&e, 0, sizeof(e));

    if (log_parse_job_rank_fork(rec, &e) < 0)
        return;

    struct job_hist_info *j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_rank_event_exists(j, EVENT_JOB_RANK_FORK, rec->event_time,
                               e.rank))
        return;

    struct job_event *ev = event_add(j);
    if (ev == NULL)
        return;

    ev->type = EVENT_JOB_RANK_FORK;
    ev->event_time = rec->event_time;
    ev->rank = e.rank;
    ev->pid = (pid_t) e.job_pid;
    ev->service_port = e.service_port;
}

static void hist_apply_rank_finish(struct job_hist *jh,
                                   const struct event_rec *rec)
{
    struct log_job_rank_finish e;
    memset(&e, 0, sizeof(e));

    if (log_parse_job_rank_finish(rec, &e) < 0)
        return;

    struct job_hist_info *j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_rank_event_exists(j, EVENT_JOB_RANK_FINISH, rec->event_time,
                               e.rank))
        return;

    struct job_event *ev = event_add(j);
    if (ev == NULL)
        return;

    ev->type = EVENT_JOB_RANK_FINISH;
    ev->event_time = rec->event_time;
    ev->rank = e.rank;
    ev->rank_end = e.end;
    ev->exit_status = e.exit_status;
    ev->usage.mem_mb = e.mem_mb;
    ev->usage.swap_mb = e.swap_mb;
    ev->usage.cpu_time = e.cpu_time;
}

static void hist_apply_ending(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_ending e;
    memset(&e, 0, sizeof(e));

    if (log_parse_job_ending(rec, &e) < 0)
        return;

    struct job_hist_info *j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_ENDING, rec->event_time))
        return;

    struct job_event *ev = event_add(j);
    if (ev == NULL)
        return;

    ev->type = EVENT_JOB_ENDING;
    ev->event_time = rec->event_time;
    ev->rank = e.rank;
    ev->reason = e.reason;
}

static void hist_apply_signal(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_signal e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_signal(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_SIGNAL, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    ev->type = EVENT_JOB_SIGNAL;
    ev->event_time = rec->event_time;
    ev->signal = e.signal_num;
}

static void hist_apply_finish(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_finish e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_finish(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_FINISH, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    j->state = e.state;
    j->uid = e.uid;
    ev->type = EVENT_JOB_FINISH;
    ev->event_time = rec->event_time;
    ev->state = e.state;
    ev->exit_status = e.exit_status;
}

static void hist_apply_pend_susp(struct job_hist *jh,
                                 const struct event_rec *rec)
{
    struct log_job_pend_susp e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_pend_susp(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_PEND_SUSP, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    j->state = JOB_HELD;
    ev->type = EVENT_JOB_PEND_SUSP;
    ev->event_time = rec->event_time;
    ev->state = JOB_HELD;
}

static void hist_apply_pend_resume(struct job_hist *jh,
                                   const struct event_rec *rec)
{
    struct log_job_pend_resume e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_pend_resume(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_PEND_RESUME, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    j->state = JOB_PENDING;
    ev->type = EVENT_JOB_PEND_RESUME;
    ev->event_time = rec->event_time;
    ev->state = JOB_PENDING;
}

static void hist_apply_susp(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_susp e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_susp(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL) {
        return;
    }

    if (hist_event_exists(j, EVENT_JOB_SUSP, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    j->state = JOB_SUSPENDED;
    ev->type = EVENT_JOB_SUSP;
    ev->event_time = rec->event_time;
    ev->state = JOB_SUSPENDED;
}

static void hist_apply_resume(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_resume e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_resume(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_RESUME, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    j->state = JOB_RUNNING;
    ev->type = EVENT_JOB_RESUME;
    ev->event_time = rec->event_time;
    ev->state = JOB_RUNNING;
}

static void hist_apply_move(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_move e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_move(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_MOVE, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    free(j->queue);
    j->queue = hist_strdup(e.to_queue);
    ev->type = EVENT_JOB_MOVE;
    ev->event_time = rec->event_time;
    ev->from_queue = hist_strdup(e.from_queue);
    ev->to_queue = hist_strdup(e.to_queue);
}

static void hist_apply_priority(struct job_hist *jh,
                                const struct event_rec *rec)
{
    struct log_job_priority e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_priority(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_PRIORITY, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    ev->type = EVENT_JOB_PRIORITY;
    ev->event_time = rec->event_time;
    ev->old_priority = e.old_priority;
    ev->new_priority = e.new_priority;
    j->priority = e.new_priority;
}

static void hist_apply_pend(struct job_hist *jh, const struct event_rec *rec)
{
    struct log_job_pend e;
    struct job_hist_info *j;
    struct job_event *ev;

    memset(&e, 0, sizeof(e));

    if (log_parse_job_pend(rec, &e) < 0)
        return;

    j = hist_find(jh, e.job_id);
    if (j == NULL)
        return;

    if (hist_event_exists(j, EVENT_JOB_PEND, rec->event_time))
        return;

    ev = event_add(j);
    if (ev == NULL)
        return;

    j->state = JOB_PENDING;
    ev->type = EVENT_JOB_PEND;
    ev->event_time = rec->event_time;
    ev->state = JOB_PENDING;
}

static void hist_apply_event(struct job_hist *jh, const struct event_rec *rec)
{
    if (rec->type == EVENT_JOB_NEW) {
        hist_apply_new(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_START) {
        hist_apply_start(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_RANK_FORK) {
        hist_apply_rank_fork(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_RANK_FINISH) {
        hist_apply_rank_finish(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_ENDING) {
        hist_apply_ending(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_SIGNAL) {
        hist_apply_signal(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_FINISH) {
        hist_apply_finish(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_PEND_SUSP) {
        hist_apply_pend_susp(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_PEND_RESUME) {
        hist_apply_pend_resume(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_SUSP) {
        hist_apply_susp(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_RESUME) {
        hist_apply_resume(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_MOVE) {
        hist_apply_move(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_PRIORITY) {
        hist_apply_priority(jh, rec);
        return;
    }
    if (rec->type == EVENT_JOB_PEND) {
        hist_apply_pend(jh, rec);
        return;
    }
}

/* -----------------------------------------------------------------------
 * Event file scanning.
 *
 * All manifest files live in the same directory. One job's events
 * can be spread over several of them: compaction rewrites a live job
 * into the new manifest, its older events stay in the archive. Scan
 * them oldest first, manifest.1, manifest.2, ..., the current
 * manifest last, so a job's events are applied in the order they
 * happened and its state is the one of its last event. Within one
 * file a job's own events are already in order. Duplicate events
 * across files are dropped by hist_event_exists() via type +
 * timestamp.
 * ----------------------------------------------------------------------- */

static int hist_scan_file(struct job_hist *jh, const char *path)
{
    FILE *fp;
    struct event_rec rec;

    fp = fopen(path, "r");
    if (fp == NULL)
        return -1;

    while (1) {
        memset(&rec, 0, sizeof(rec));
        if (log_read_hdr(fp, &rec) < 0)
            break;
        hist_apply_event(jh, &rec);
    }

    fclose(fp);
    return 0;
}

/* manifest.N -> N, the current manifest after every archive */
static long long hist_manifest_seq(const char *name)
{
    if (name[8] == '\0')
        return LLONG_MAX;
    return strtoll(name + 9, NULL, 10);
}

static int hist_is_manifest(const char *name)
{
    const char *p;

    if (strncmp(name, "manifest", 8) != 0)
        return 0;

    p = name + 8;
    if (*p == '\0')
        return 1;

    if (*p != '.')
        return 0;

    p++;
    if (*p == '\0')
        return 0;

    while (*p != '\0') {
        if (*p < '0' || *p > '9')
            return 0;
        p++;
    }

    return 1;
}

static int hist_manifest_filter(const struct dirent *de)
{
    return hist_is_manifest(de->d_name);
}

static int hist_manifest_cmp(const struct dirent **a, const struct dirent **b)
{
    long long sa = hist_manifest_seq((*a)->d_name);
    long long sb = hist_manifest_seq((*b)->d_name);

    if (sa < sb)
        return -1;
    if (sa > sb)
        return 1;
    return 0;
}

static int hist_scan_events(struct job_hist *jh)
{
    char dir[PATH_MAX];
    char path[PATH_MAX];
    struct dirent **list;
    int rc = 0;

    int n = snprintf(dir, sizeof(dir), "%s/mbd", ll_params[LL_STATE_DIR].val);
    if (n < 0 || n >= (int) sizeof(dir))
        return -1;

    int nfiles = scandir(dir, &list, hist_manifest_filter, hist_manifest_cmp);
    if (nfiles < 0) {
        /* no state directory yet: no history */
        if (errno == ENOENT)
            return 0;
        return -1;
    }

    for (int i = 0; i < nfiles; i++) {
        n = snprintf(path, sizeof(path), "%s/%s", dir, list[i]->d_name);
        if (n < 0 || n >= (int) sizeof(path)) {
            rc = -1;
            break;
        }

        /* a compaction renames manifest to manifest.N under us */
        if (hist_scan_file(jh, path) < 0 && errno != ENOENT) {
            rc = -1;
            break;
        }
    }

    for (int i = 0; i < nfiles; i++)
        free(list[i]);
    free(list);

    return rc;
}

static int hist_job_cmp(const void *a, const void *b)
{
    const struct job_hist_info *ja = (const struct job_hist_info *) a;
    const struct job_hist_info *jb = (const struct job_hist_info *) b;

    if (ja->job_id < jb->job_id)
        return -1;
    if (ja->job_id > jb->job_id)
        return 1;
    return 0;
}

/* -----------------------------------------------------------------------
 * Public API
 * ----------------------------------------------------------------------- */

struct job_hist_info *llb_hist_info(int64_t job_id, int64_t array_id,
                                    int32_t array_index, uid_t uid,
                                    int32_t *num)
{
    struct job_hist jh;

    if (num == NULL)
        return NULL;

    *num = 0;

    memset(&jh, 0, sizeof(jh));
    jh.job_id = job_id;
    jh.array_id = array_id;
    jh.array_index = array_index;
    jh.uid = uid;

    if (ll_hash_init(&jh.job_hash, 16411) < 0) {
        errno = ENOMEM;
        return NULL;
    }

    errno = 0;

    if (ll_init() < 0) {
        ll_hash_clear(&jh.job_hash, NULL);
        errno = EINVAL;
        return NULL;
    }

    /*
     * uid==0 is root. mbd_user is the batch admin.
     * Either one sees all jobs unless a specific job_id was given,
     * in which case hist_match_new still checks ownership for
     * non-admin callers (see hist_match_new comment above).
     */
    if (llb_caller_is_admin())
        jh.all = 1;

    if (hist_scan_events(&jh) < 0) {
        ll_hash_clear(&jh.job_hash, NULL);
        llb_free_hist_info(jh.jobs, jh.num_jobs);
        return NULL;
    }

    ll_hash_clear(&jh.job_hash, NULL);

    if (jh.num_jobs == 0) {
        free(jh.jobs);
        errno = 0;
        return NULL;
    }

    qsort(jh.jobs, jh.num_jobs, sizeof(struct job_hist_info), hist_job_cmp);

    *num = jh.num_jobs;
    return jh.jobs;
}
