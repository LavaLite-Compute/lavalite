/* Copyright (C) LavaLite Contributors
 * GPL v2
 */
#include "config.h"
#include <errno.h>
#include <getopt.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "llbatch.h"
#include "batch/lib/log.h"
#include "base/lib/ll.conf.h"

static const char *fmt_time(time_t t)
{
    static char buf[32];

    if (t == 0)
        return "-";
    strftime(buf, sizeof(buf), "%b %d %H:%M:%S", localtime(&t));
    return buf;
}

static void fmt_jobid(const struct job_hist_info *j, char *buf, size_t len)
{
    if (j->array_id != 0)
        snprintf(buf, len, "%ld[%d]", j->array_id, j->array_index);
    else
        snprintf(buf, len, "%ld", j->job_id);
}

static const char *str_or_dash(const char *s)
{
    if (s == NULL || s[0] == '\0')
        return "-";
    return s;
}

static const char *event_type_str(int32_t type)
{
    switch (type) {
    case EVENT_JOB_NEW:
        return "Submitted";
    case EVENT_JOB_START:
        return "Dispatched";
    case EVENT_JOB_RANK_FORK:
        return "Forked";
    case EVENT_JOB_RANK_FINISH:
        return "Host done";
    case EVENT_JOB_ENDING:
        return "Ending";
    case EVENT_JOB_SIGNAL:
        return "Signal";
    case EVENT_JOB_FINISH:
        return "Finished";
    case EVENT_JOB_PEND_SUSP:
        return "Suspended (pend)";
    case EVENT_JOB_PEND_RESUME:
        return "Resumed (pend)";
    case EVENT_JOB_SUSP:
        return "Suspended";
    case EVENT_JOB_RESUME:
        return "Resumed";
    case EVENT_JOB_MOVE:
        return "Moved queue";
    case EVENT_JOB_PRIORITY:
        return "Priority";
    case EVENT_JOB_PEND:
        return "Pending";
    default:
        return "?";
    }
}

static const struct job_event *find_event(const struct job_hist_info *j,
                                          int32_t type)
{
    int32_t i;

    for (i = 0; i < j->num_events; i++) {
        if (j->events[i].type == type)
            return &j->events[i];
    }

    return NULL;
}

static void print_run_hosts(const char *s, int indent)
{
    char buf[LL_BUFSIZ_4K];
    char *tok;
    int col;

    snprintf(buf, sizeof(buf), "%s", s);
    col = indent;

    for (tok = strtok(buf, " "); tok != NULL; tok = strtok(NULL, " ")) {
        int len = (int) strlen(tok);
        if (col + 1 + len > 80 && col > indent) {
            printf("\n%*s", indent, "");
            col = indent;
        }
        printf(" %s", tok);
        col += 1 + len;
    }
    printf("\n");
}

/* the host of rank in the run hosts of a JOB_START, "hostA hostB" */
static void rank_host(const char *run_hosts, int32_t rank, char *buf,
                      size_t len)
{
    char tmp[LL_BUFSIZ_4K];
    char *save;
    int32_t i = 0;

    snprintf(buf, len, "-");
    if (run_hosts == NULL)
        return;

    snprintf(tmp, sizeof(tmp), "%s", run_hosts);
    char *tok = strtok_r(tmp, " ", &save);
    while (tok != NULL) {
        if (i == rank) {
            snprintf(buf, len, "%s", tok);
            return;
        }
        i++;
        tok = strtok_r(NULL, " ", &save);
    }
}

static const char *rank_end_str(int32_t end)
{
    switch (end) {
    case RANK_END_DONE:
        return "done";
    case RANK_END_EXIT:
        return "exit";
    case RANK_END_REJECT:
        return "rejected";
    case RANK_END_LOST:
        return "lost";
    default:
        return "?";
    }
}

/* -----------------------------------------------------------------------
 * compact history table
 * ----------------------------------------------------------------------- */

struct col_widths {
    int jobid;
    int user;
    int stat;
    int queue;
    int run_hosts;
    int name;
    int pri;
};

static int imax(int a, int b)
{
    if (a > b)
        return a;
    return b;
}

static int ndigits(int64_t n)
{
    int d;

    if (n <= 0)
        return 1;
    d = 0;
    while (n > 0) {
        d++;
        n /= 10;
    }
    return d;
}

static int run_hosts_width(const char *s)
{
    char buf[LL_BUFSIZ_4K];
    int max = 0;

    if (s == NULL || s[0] == '\0')
        return 1;

    snprintf(buf, sizeof(buf), "%s", s);

    char *tok = strtok(buf, " ");
    while (tok != NULL) {
        int len = (int) strlen(tok);
        if (len > max)
            max = len;
        tok = strtok(NULL, " ");
    }
    return max;
}

static void compute_widths(struct job_hist_info *jobs, int n,
                           struct col_widths *w)
{
    int i;

    w->jobid = (int) strlen("JOBID");
    w->user = (int) strlen("USER");
    w->stat = (int) strlen("STAT");
    w->queue = (int) strlen("QUEUE");
    w->run_hosts = (int) strlen("RUN_HOSTS");
    w->name = (int) strlen("JOB_NAME");
    w->pri = (int) strlen("PRI");

    for (i = 0; i < n; i++) {
        const struct job_hist_info *j = &jobs[i];
        const struct job_event *start = find_event(j, EVENT_JOB_START);
        const char *rh = NULL;

        if (start != NULL)
            rh = start->run_hosts;

        char jobid[64];
        fmt_jobid(j, jobid, sizeof(jobid));

        w->jobid = imax(w->jobid, (int) strlen(jobid));
        w->user = imax(w->user, (int) strlen(str_or_dash(j->username)));
        w->stat = imax(w->stat, (int) strlen(llb_job_state_str(j->state)));
        w->queue = imax(w->queue, (int) strlen(str_or_dash(j->queue)));
        w->run_hosts = imax(w->run_hosts, run_hosts_width(rh));
        w->name = imax(w->name, (int) strlen(str_or_dash(j->name)));
        w->pri = imax(w->pri, ndigits(j->priority));
    }
}

static void print_compact_header(const struct col_widths *w)
{
    printf("%-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %s\n", w->jobid, "JOBID",
           w->user, "USER", w->stat, "STAT", w->queue, "QUEUE", w->pri, "PRI",
           w->run_hosts, "RUN_HOSTS", w->name, "JOB_NAME", "SUBMIT_TIME");
}

static void print_job_compact(const struct job_hist_info *j,
                              const struct col_widths *w)
{
    const struct job_event *start = find_event(j, EVENT_JOB_START);
    char buf[LL_BUFSIZ_4K];
    char *tok;
    int first = 1;
    const char *rh = NULL;

    if (start != NULL && start->run_hosts != NULL &&
        start->run_hosts[0] != '\0')
        rh = start->run_hosts;

    char jobid[64];
    fmt_jobid(j, jobid, sizeof(jobid));

    if (rh == NULL) {
        printf("%-*s  %-*s  %-*s  %-*s  %-*d  %-*s  %-*s  %s\n", w->jobid,
               jobid, w->user, str_or_dash(j->username), w->stat,
               llb_job_state_str(j->state), w->queue, str_or_dash(j->queue),
               w->pri, j->priority, w->run_hosts, "-", w->name,
               str_or_dash(j->name), fmt_time(j->submit_time));
        return;
    }

    snprintf(buf, sizeof(buf), "%s", rh);
    tok = strtok(buf, " ");
    while (tok != NULL) {
        if (first) {
            printf("%-*s  %-*s  %-*s  %-*s  %-*d  %-*s  %-*s  %s\n", w->jobid,
                   jobid, w->user, str_or_dash(j->username), w->stat,
                   llb_job_state_str(j->state), w->queue, str_or_dash(j->queue),
                   w->pri, j->priority, w->run_hosts, tok, w->name,
                   str_or_dash(j->name), fmt_time(j->submit_time));
            first = 0;
        } else {
            printf("%-*s  %-*s  %-*s  %-*s  %-*s  %-*s\n", w->jobid, "",
                   w->user, "", w->stat, "", w->queue, "", w->pri, "",
                   w->run_hosts, tok);
        }
        tok = strtok(NULL, " ");
    }
}

/* -----------------------------------------------------------------------
 * print_job_full: sidecar + event sequence
 * used by both bhist <job_id> and bhist -l
 * ----------------------------------------------------------------------- */

static void print_job_full(const struct job_hist_info *j)
{
    const struct job_event *start = find_event(j, EVENT_JOB_START);
    int i;

    char jobref[64];
    fmt_jobid(j, jobref, sizeof(jobref));

    printf("Job <%s>  User <%s>  Queue <%s>  Status <%s>\n", jobref,
           str_or_dash(j->username), str_or_dash(j->queue),
           llb_job_state_str(j->state));

    if (j->array_id != 0) {
        printf("  Job ID:       %ld\n", j->job_id);
        printf("  Array range:  %d-%d:%d\n", j->array_start, j->array_end,
               j->array_stride);
    }

    printf("  Submitted:    %s\n", fmt_time(j->submit_time));
    if (j->submit_host != NULL && j->submit_host[0] != '\0')
        printf("  Submit host:  %s\n", j->submit_host);
    if (j->name != NULL && j->name[0] != '\0')
        printf("  Name:         %s\n", j->name);
    if (j->project != NULL && j->project[0] != '\0')
        printf("  Project:      %s\n", j->project);
    if (j->comment != NULL && j->comment[0] != '\0')
        printf("  Comment:      %s\n", j->comment);

    printf("  CWD:          %s\n", str_or_dash(j->cwd));
    printf("  Command:      %s\n", str_or_dash(j->command));
    printf("  Priority:     %d\n", j->priority);

    if (j->depend_cond != NULL && j->depend_cond[0] != '\0')
        printf("  Depends:      %s\n", j->depend_cond);
    if (j->in_file != NULL && j->in_file[0] != '\0')
        printf("  stdin:        %s\n", j->in_file);
    if (j->out_file != NULL && j->out_file[0] != '\0')
        printf("  stdout:       %s\n", j->out_file);
    if (j->err_file != NULL && j->err_file[0] != '\0')
        printf("  stderr:       %s\n", j->err_file);

    printf("  Requested resources:  %d host(s)  %d cpu(s)/host"
           "  %d gpu(s)/host  %lu MB mem\n",
           j->num_hosts, j->num_cpus, j->num_gpus, j->mem_mb);

    if (j->gpu_model != NULL && j->gpu_model[0] != '\0')
        printf("  GPU model:    %s\n", j->gpu_model);
    if (j->machines != NULL && j->machines[0] != '\0')
        printf("  Machines:     %s\n", j->machines);
    if (j->tokenpool != NULL && j->tokenpool[0] != '\0')
        printf("  Token pool:   %s\n", j->tokenpool);
    if (j->begin_time != 0)
        printf("  Begin:        %s\n", fmt_time(j->begin_time));
    if (j->term_time != 0)
        printf("  Terminate:    %s\n", fmt_time(j->term_time));
    if (j->run_limit != 0)
        printf("  Run limit:    %d:%02d\n", j->run_limit / 3600,
               (j->run_limit % 3600) / 60);

    printf("\n");

    /* the hosts of the last dispatch, to name the host of a rank */
    const char *run_hosts = NULL;

    for (i = 0; i < j->num_events; i++) {
        const struct job_event *e = &j->events[i];
        char host[LL_BUFSIZ_256];

        if (e->type == EVENT_JOB_START)
            run_hosts = e->run_hosts;

        /* a job of one host: its rank 0 finish is the job's, the
         * Finished line says it. A reject or a lost job is shown */
        if (e->type == EVENT_JOB_RANK_FINISH && j->num_hosts == 1
            && (e->rank_end == RANK_END_DONE || e->rank_end == RANK_END_EXIT))
            continue;

        printf("  %s  %s", fmt_time(e->event_time), event_type_str(e->type));

        switch (e->type) {
        case EVENT_JOB_START:
            if (e->run_hosts != NULL && e->run_hosts[0] != 0) {
                printf(" to: ");
                print_run_hosts(e->run_hosts, 34);
            } else {
                printf("\n");
            }
            if (e->gpu_assigned != NULL && e->gpu_assigned[0] != 0)
                printf("  %*s  GPU devices:  %s\n", 14, "", e->gpu_assigned);
            continue;
        case EVENT_JOB_RANK_FORK:
            if (j->num_hosts > 1) {
                rank_host(run_hosts, e->rank, host, sizeof(host));
                printf("  rank %d on %s", e->rank, host);
            }
            printf("  pid: %d", (int) e->pid);
            if (e->service_port != 0)
                printf(" port: %d", e->service_port);
            break;
        case EVENT_JOB_RANK_FINISH:
            rank_host(run_hosts, e->rank, host, sizeof(host));
            printf("  rank %d on %s %s", e->rank, host,
                   rank_end_str(e->rank_end));
            if (e->rank_end == RANK_END_DONE || e->rank_end == RANK_END_EXIT)
                printf(" exit_status: %d cpu: %.2fs mem: %luMB",
                       e->exit_status, e->usage.cpu_time, e->usage.mem_mb);
            break;
        case EVENT_JOB_ENDING:
            rank_host(run_hosts, e->rank, host, sizeof(host));
            if (e->reason == END_EXIT)
                printf("  rank %d on %s failed, the others killed", e->rank,
                       host);
            else
                printf("  rank %d on %s rejected or lost, the others "
                       "killed, back to pending", e->rank, host);
            break;
        case EVENT_JOB_SIGNAL:
            printf("  signal: %d", e->signal);
            break;
        case EVENT_JOB_FINISH:
            printf("  state: %s exit_status: %d", llb_job_state_str(e->state),
                   e->exit_status);
            break;
        case EVENT_JOB_MOVE:
            printf("  %s -> %s", str_or_dash(e->from_queue),
                   str_or_dash(e->to_queue));
            break;
        case EVENT_JOB_PRIORITY:
            printf("  %d -> %d", e->old_priority, e->new_priority);
            break;
        default:
            break;
        }

        printf("\n");
    }

    if (j->usage.cpu_time > 0 || j->usage.mem_mb > 0) {
        printf("\n");
        printf("  CPU time:     %.2f sec\n", j->usage.cpu_time);
        printf("  Max memory:   %lu MB\n", j->usage.mem_mb);
        printf("  Max swap:     %lu MB\n", j->usage.swap_mb);
    }

    if (start == NULL && (j->state == JOB_DONE || j->state == JOB_EXITED))
        printf("  Never dispatched.\n");
}

static int parse_job_ref(const char *s, int64_t *job_id, int64_t *array_id,
                         int32_t *array_index)
{
    char *end;
    long long id;

    *job_id = 0;
    *array_id = 0;
    *array_index = 0;

    errno = 0;
    id = strtoll(s, &end, 10);
    if (errno != 0 || end == s || id <= 0)
        return -1;

    if (*end == '\0') {
        *job_id = (int64_t) id;
        return 0;
    }

    if (*end != '[')
        return -1;

    char *p = end + 1;
    char *idx_end;

    errno = 0;
    long idx = strtol(p, &idx_end, 10);
    if (errno != 0 || idx_end == p || idx < INT32_MIN || idx > INT32_MAX)
        return -1;

    if (*idx_end != ']' || idx_end[1] != '\0')
        return -1;

    *array_id = (int64_t) id;
    *array_index = (int32_t) idx;

    return 0;
}

/* -----------------------------------------------------------------------
 * Main
 * ----------------------------------------------------------------------- */

static void usage(void)
{
    fprintf(
        stderr,
        "Usage: bhist [options] [job_id]\n"
        "\n"
        "Display job history. Without arguments, shows a compact summary for\n"
        "the current user.\n"
        "\n"
        "Options:\n"
        "  -u, --user USER          Jobs of USER (admin only, unless USER is\n"
        "                           yourself)\n"
        "  -l, --long               Full detail for all jobs\n"
        "  -r, --run                Only jobs currently running\n"
        "  -p, --pend               Only jobs currently pending\n"
        "  -m, --machines HOSTS     Only jobs dispatched to HOSTS, a blank\n"
        "                           separated list, may be repeated\n"
        "  -h, --help               Display this help and exit\n"
        "  -V, --version            Output version information and exit\n"
        "\n"
        "Arguments:\n"
        "  job_id                   Full detail for a specific job\n");
}

static struct option longopts[] = {{"help", no_argument, NULL, 'h'},
                                   {"version", no_argument, NULL, 'V'},
                                   {"user", required_argument, NULL, 'u'},
                                   {"long", no_argument, NULL, 'l'},
                                   {"run", no_argument, NULL, 'r'},
                                   {"pend", no_argument, NULL, 'p'},
                                   {"machines", required_argument, NULL, 'm'},
                                   {NULL, 0, NULL, 0}};

/*
 * Compact jobs[] in place, keeping only entries matching 'state'.
 * j->state here is the state derived from the last replayed event
 * (hist_apply_start/pend/susp/finish), not a live mbd query -- bhist
 * never talks to mbd. Dropped entries are freed with
 * llb_free_hist_entry(), which releases only that entry's owned
 * fields -- unlike llb_free_hist_info(), it never touches the array
 * pointer itself, so it's safe to call on a mid-array element.
 */
static int32_t filter_by_state(struct job_hist_info *jobs, int32_t njobs,
                               int32_t state)
{
    int32_t kept = 0;
    int32_t i;

    for (i = 0; i < njobs; i++) {
        if (jobs[i].state != state) {
            llb_free_hist_entry(&jobs[i]);
            continue;
        }
        if (kept != i)
            jobs[kept] = jobs[i];
        kept++;
    }

    return kept;
}

/* -m: hosts to filter on, from one or more -m arguments, each a
 * blank separated list. Not checked against the configuration: a
 * host removed from llb.hosts is still in the old manifests.
 */
static char **mhosts;
static int nmhosts;

static int add_hosts(const char *arg)
{
    char *buf = strdup(arg);
    if (buf == NULL)
        return -1;

    char *save;
    char *tok = strtok_r(buf, " \t", &save);
    while (tok != NULL) {
        char **p = realloc(mhosts, (nmhosts + 1) * sizeof(char *));
        if (p == NULL) {
            free(buf);
            return -1;
        }
        mhosts = p;
        mhosts[nmhosts] = strdup(tok);
        if (mhosts[nmhosts] == NULL) {
            free(buf);
            return -1;
        }
        nmhosts++;
        tok = strtok_r(NULL, " \t", &save);
    }

    free(buf);
    return 0;
}

/* a job matches if any of its dispatches, any JOB_START, went to a
 * host in the -m list; JOB_START run_hosts is "hostA hostB"
 */
static int job_on_hosts(const struct job_hist_info *j)
{
    for (int32_t e = 0; e < j->num_events; e++) {
        const struct job_event *ev = &j->events[e];

        if (ev->type != EVENT_JOB_START || ev->run_hosts == NULL)
            continue;

        char buf[LL_BUFSIZ_4K];
        snprintf(buf, sizeof(buf), "%s", ev->run_hosts);

        char *save;
        char *tok = strtok_r(buf, " ", &save);
        while (tok != NULL) {
            for (int i = 0; i < nmhosts; i++) {
                if (strcmp(tok, mhosts[i]) == 0)
                    return 1;
            }
            tok = strtok_r(NULL, " ", &save);
        }
    }

    return 0;
}

/* same compaction as filter_by_state() */
static int32_t filter_by_hosts(struct job_hist_info *jobs, int32_t njobs)
{
    int32_t kept = 0;

    for (int32_t i = 0; i < njobs; i++) {
        if (!job_on_hosts(&jobs[i])) {
            llb_free_hist_entry(&jobs[i]);
            continue;
        }
        if (kept != i)
            jobs[kept] = jobs[i];
        kept++;
    }

    return kept;
}

int main(int argc, char **argv)
{
    int64_t job_id = 0;
    uid_t uid = getuid();
    int32_t njobs = 0;
    int full = 0;
    int running_only = 0;
    int pending_only = 0;
    int cc;
    struct passwd *pw;

    if (ll_init() < 0) {
        fprintf(stderr, "bhist: failed loading configuration\n");
        return 1;
    }

    while ((cc = getopt_long(argc, argv, "hVu:lrpm:", longopts, NULL)) != EOF) {
        switch (cc) {
        case 'V':
            printf("%s\n", LAVALITE_VERSION_STR);
            return 0;
        case 'h':
            usage();
            return 0;
        case 'u':
            pw = getpwnam(optarg);
            if (pw == NULL) {
                fprintf(stderr, "bhist: unknown user '%s'\n", optarg);
                return 1;
            }
            /* Only admin may pull another user's history. Asking
             * for yourself by name needs no extra privilege.
             */
            if (pw->pw_uid != getuid() && !llb_caller_is_admin()) {
                fprintf(stderr, "bhist: permission denied\n");
                return 1;
            }
            uid = pw->pw_uid;
            break;
        case 'l':
            full = 1;
            break;
        case 'r':
            running_only = 1;
            break;
        case 'p':
            pending_only = 1;
            break;
        case 'm':
            if (add_hosts(optarg) < 0) {
                fprintf(stderr, "bhist: %s\n", strerror(errno));
                return 1;
            }
            break;
        default:
            usage();
            return 1;
        }
    }

    if (running_only && pending_only) {
        fprintf(stderr, "bhist: -r and -p are mutually exclusive\n");
        return 1;
    }

    int64_t array_id = 0;
    int32_t array_index = 0;
    if (optind < argc) {
        if (parse_job_ref(argv[optind], &job_id, &array_id, &array_index) < 0) {
            fprintf(stderr, "bhist: invalid job reference '%s'\n",
                    argv[optind]);
            return 1;
        }
        ++optind;
    }

    if (optind < argc) {
        usage();
        return 1;
    }

    struct job_hist_info *jobs =
        llb_hist_info(job_id, array_id, array_index, uid, &njobs);
    if (jobs == NULL) {
        if (errno != 0) {
            fprintf(stderr, "bhist: %s\n", strerror(errno));
            return 1;
        }
        printf("No historical jobs found.\n");
        return 0;
    }

    if (running_only || pending_only) {
        int32_t want = JOB_PENDING;

        if (running_only)
            want = JOB_RUNNING;

        njobs = filter_by_state(jobs, njobs, want);
        if (njobs == 0) {
            const char *what = "pending";

            if (running_only)
                what = "running";

            free(jobs);
            printf("No %s jobs found.\n", what);
            return 0;
        }
    }

    if (nmhosts > 0) {
        njobs = filter_by_hosts(jobs, njobs);
        if (njobs == 0) {
            free(jobs);
            printf("No historical jobs found.\n");
            return 0;
        }
    }

    struct col_widths w;

    if (job_id <= 0 && array_id == 0 && !full) {
        compute_widths(jobs, njobs, &w);
        print_compact_header(&w);
    }

    for (int i = 0; i < njobs; i++) {
        if (job_id > 0 || array_id != 0 || full) {
            print_job_full(&jobs[i]);
            if (i + 1 < njobs)
                printf("\n");
        } else {
            print_job_compact(&jobs[i], &w);
        }
    }

    llb_free_hist_info(jobs, njobs);
    return 0;
}
