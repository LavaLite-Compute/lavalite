/*
 * Copyright (C) LavaLite Contributors
 *
 * bsub - submit a batch job to LavaLite.
 */
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <getopt.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <pwd.h>
#include <sys/types.h>

#include "llbatch.h"

static void usage(FILE *f)
{
    fprintf(
        f,
        "Usage: bsub [options] command [arguments]\n"
        "\n"
        "Job identity:\n"
        "  -q, --queue QUEUE        Queue name (default: system default)\n"
        "  -J, --name NAME          Job name\n"
        "  -P, --project NAME       Project name\n"
        "  -C, --comment TEXT       User comment, ignored by scheduler\n"
        "\n"
        "Resources (per host):\n"
        "  -n, --cpus N             CPUs per host (default: 1)\n"
        "  -N, --nhosts N           Number of execution hosts (default: 1)\n"
        "  -M, --mem SIZE           Memory per host: n[M|G] (default MB)\n"
        "  -s, --storage SIZE       Local scratch storage per host: n[M|G]\n"
        "                           (default GB)\n"
        "  -g, --gpus N             GPUs per host (default: 0)\n"
        "  -G, --gpu-model NAME     Required GPU model (requires --gpus)\n"
        "  -x, --exclusive          Exclusive host, no job sharing\n"
        "\n"
        "Cluster resources:\n"
        "  -T, --tokens NAME=N      N tokens from the named pool (repeatable)\n"
        "\n"
        "Placement:\n"
        "  -m, --machines \"h ...\"   Restrict to listed hosts or host groups\n"
        "  -E, --every-host         Run the command on every host of the job\n"
        "\n"
        "I/O:\n"
        "  -o, --stdout PATH        Standard output (default: stdout.<jobid>)\n"
        "  -e, --stderr PATH        Standard error (default: stderr.<jobid>)\n"
        "  -i, --stdin PATH         Standard input (default: /dev/null)\n"
        "\n"
        "Scheduling:\n"
        "  -H, --hold               Submit in HELD state\n"
        "  -a, --array S-E[:STRIDE] Submit an array job, S must be >= 1\n"
        "  -b, --begin [day:]h:m    Do not dispatch before this time\n"
        "  -t, --terminate [d:]h:m  Terminate at deadline (SIGUSR2 + kill)\n"
        "  -W, --time [h:]m         Run limit, counted from job start\n"
        "  -w, --dependency EXPR    Hold until EXPR is satisfied. EXPR uses\n"
        "                           done(id)/exit(id)/ended(id) terms "
        "combined\n"
        "                           with && || ! and parentheses; ended(id)\n"
        "                           means done(id) || exit(id).\n"
        "\n"
        "  -h, --help               Display this help and exit\n"
        "  -V, --version            Output version information and exit\n");
}

/*
 * Parse [[day:]hour:]minute into an absolute time_t.
 * At least hour:minute must be given.
 */
static int parse_time_arg(const char *arg, time_t *out)
{
    int fields[4];
    int nf = 0;
    char buf[64];
    char *p;

    if (strlen(arg) >= sizeof(buf)) {
        return -1;
    }
    strcpy(buf, arg);

    for (p = buf; *p; p++) {
        if (*p == ':') {
            nf++;
        }
    }
    nf++;

    if (nf < 2 || nf > 4) {
        return -1;
    }

    int i = 0;
    p = buf;
    while (p != NULL && i < nf) {
        char *colon = strchr(p, ':');
        if (colon) {
            *colon = '\0';
        }
        char *end;
        long v = strtol(p, &end, 10);
        if (*end != '\0' || v < 0) {
            return -1;
        }
        fields[i++] = (int) v;
        p = colon ? colon + 1 : NULL;
    }

    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    tm->tm_sec = 0;
    tm->tm_min = fields[nf - 1];
    tm->tm_hour = fields[nf - 2];
    if (nf >= 3) {
        tm->tm_mday = fields[nf - 3];
    }
    if (nf == 4) {
        tm->tm_mon = fields[0] - 1;
    }
    tm->tm_isdst = -1;

    time_t t = mktime(tm);
    if (t < 0) {
        return -1;
    }

    if (t <= now) {
        if (nf == 2) {
            t += 86400;
        } else if (nf == 3) {
            tm->tm_mon++;
            t = mktime(tm);
        } else {
            tm->tm_year++;
            t = mktime(tm);
        }
    }

    *out = t;
    return 0;
}

/*
 * Parse memory/storage string: n[M|G] -> MB.
 * Plain integer is MB.
 */
static int parse_mem(const char *arg, uint64_t *out)
{
    char *end;
    unsigned long long v = strtoull(arg, &end, 10);

    if (end == arg)
        return -1;

    if (*end == '\0' || *end == 'M')
        *out = (uint64_t) v;
    else if (*end == 'G')
        *out = (uint64_t) v * 1024;
    else
        return -1;

    return 0;
}

/*
 * Build the command string from remaining argv.
 */
static char *build_command(int argc, char **argv, int idx)
{
    size_t len = 0;
    int i;

    for (i = idx; i < argc; i++) {
        len += strlen(argv[i]) + 1;
    }

    if (len == 0) {
        return NULL;
    }

    char *cmd = malloc(len + 1);
    if (cmd == NULL) {
        return NULL;
    }

    cmd[0] = '\0';
    for (i = idx; i < argc; i++) {
        if (i > idx) {
            strcat(cmd, " ");
        }
        strcat(cmd, argv[i]);
    }

    return cmd;
}

static int count_machines(const char *machines)
{
    int n = 0;
    const char *p = machines;

    while (*p != '\0') {
        while (*p == ',' || *p == ' ')
            p++;
        if (*p != '\0') {
            n++;
            while (*p != '\0' && *p != ',' && *p != ' ')
                p++;
        }
    }
    return n;
}

/* a host named twice in --machines: return 1 and the name in dup. Only
 * the names as written, mbd also checks the members of groups
 */
static int machines_dup(const char *machines, char *dup, size_t dupsz)
{
    char buf[4096];
    char *names[1024];
    char *save;
    int n = 0;

    snprintf(buf, sizeof(buf), "%s", machines);
    char *tok = strtok_r(buf, ", ", &save);
    while (tok != NULL && n < 1024) {
        for (int i = 0; i < n; i++) {
            if (strcmp(names[i], tok) == 0) {
                snprintf(dup, dupsz, "%s", tok);
                return 1;
            }
        }
        names[n] = tok;
        n++;
        tok = strtok_r(NULL, ", ", &save);
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct job_submit js;
    int64_t job_id;
    int rc;

    memset(&js, 0, sizeof(js));

    static const struct option opts[] = {
        {"queue", required_argument, NULL, 'q'},
        {"name", required_argument, NULL, 'J'},
        {"project", required_argument, NULL, 'P'},
        {"comment", required_argument, NULL, 'C'},
        {"cpus", required_argument, NULL, 'n'},
        {"nhosts", required_argument, NULL, 'N'},
        {"mem", required_argument, NULL, 'M'},
        {"storage", required_argument, NULL, 's'},
        {"gpus", required_argument, NULL, 'g'},
        {"gpu-model", required_argument, NULL, 'G'},
        {"tokens", required_argument, NULL, 'T'},
        {"exclusive", no_argument, NULL, 'x'},
        {"every-host", no_argument, NULL, 'E'},
        {"machines", required_argument, NULL, 'm'},
        {"stdout", required_argument, NULL, 'o'},
        {"stderr", required_argument, NULL, 'e'},
        {"stdin", required_argument, NULL, 'i'},
        {"hold", no_argument, NULL, 'H'},
        {"array", required_argument, NULL, 'a'},
        {"begin", required_argument, NULL, 'b'},
        {"terminate", required_argument, NULL, 't'},
        {"time", required_argument, NULL, 'W'},
        {"dependency", required_argument, NULL, 'w'},
        {"help", no_argument, NULL, 'h'},
        {"version", no_argument, NULL, 'V'},
        {NULL, 0, NULL, 0}};

    int c;
    while ((c = getopt_long(argc, argv,
                            "+q:J:P:C:n:N:M:s:g:G:T:xEm:o:e:i:Ha:b:t:W:w:hV",
                            opts, NULL)) != -1) {
        switch (c) {
        case 'q':
            js.queue = optarg;
            break;
        case 'J':
            js.name = optarg;
            break;
        case 'P':
            js.project = optarg;
            break;
        case 'C':
            js.comment = optarg;
            break;
        case 'n': {
            char *end;
            long v = strtol(optarg, &end, 10);
            if (*end != '\0' || v <= 0) {
                fprintf(stderr, "bsub: --cpus: invalid value '%s'\n", optarg);
                return 1;
            }
            js.num_cpus = (int32_t) v;
            break;
        }
        case 'N': {
            char *end;
            long v = strtol(optarg, &end, 10);
            if (*end != '\0' || v <= 0) {
                fprintf(stderr, "bsub: --nhosts: invalid value '%s'\n", optarg);
                return 1;
            }
            js.num_hosts = (int32_t) v;
            break;
        }
        case 'M':
            if (parse_mem(optarg, &js.mem_mb) < 0) {
                fprintf(stderr, "bsub: --mem: invalid value '%s'\n", optarg);
                return 1;
            }
            break;
        case 's':
            if (parse_mem(optarg, &js.storage_mb) < 0) {
                fprintf(stderr, "bsub: --storage: invalid value '%s'\n",
                        optarg);
                return 1;
            }
            break;
        case 'g': {
            char *end;
            long v = strtol(optarg, &end, 10);
            if (*end != '\0' || v < 0) {
                fprintf(stderr, "bsub: --gpus: invalid value '%s'\n", optarg);
                return 1;
            }
            js.num_gpus = (int32_t) v;
            break;
        }
        case 'G':
            js.gpu_model = optarg;
            break;
        case 'T': {
            /* validate format: name=N */
            char *eq = strchr(optarg, '=');
            if (eq == NULL || eq == optarg) {
                fprintf(stderr,
                        "bsub: --tokens: invalid format '%s', "
                        "expected name=N\n",
                        optarg);
                return 1;
            }
            char *end;
            long v = strtol(eq + 1, &end, 10);
            if (*end != '\0' || v <= 0) {
                fprintf(stderr, "bsub: --tokens: invalid count in '%s'\n",
                        optarg);
                return 1;
            }
            /* append to tokenpool string: "existing,name=N" */
            if (js.tokenpool == NULL) {
                js.tokenpool = strdup(optarg);
            } else {
                char *prev = js.tokenpool;
                if (asprintf(&js.tokenpool, "%s,%s", prev, optarg) < 0) {
                    fprintf(stderr, "bsub: out of memory\n");
                    free(prev);
                    return 1;
                }
                free(prev);
            }
            break;
        }
        case 'x':
            js.flags |= JOB_FLAG_EXCLUSIVE;
            break;
        case 'E':
            js.flags |= JOB_FLAG_EVERY_HOST;
            break;
        case 'm':
            js.machines = optarg;
            break;
        case 'o':
            js.out_file = optarg;
            break;
        case 'e':
            js.err_file = optarg;
            break;
        case 'i':
            js.in_file = optarg;
            break;
        case 'H':
            js.flags |= JOB_FLAG_HOLD;
            break;
        case 'a':
            if (llb_parse_array(optarg, &js.array_start, &js.array_end,
                                &js.array_stride) < 0) {
                fprintf(stderr, "bsub: --array: invalid spec '%s'\n", optarg);
                return 1;
            }
            js.flags |= JOB_FLAG_ARRAY;
            break;
        case 'b':
            if (parse_time_arg(optarg, &js.begin_time) < 0) {
                fprintf(stderr, "bsub: --begin: invalid time '%s'\n", optarg);
                return 1;
            }
            break;
        case 't':
            if (parse_time_arg(optarg, &js.term_time) < 0) {
                fprintf(stderr, "bsub: --terminate: invalid time '%s'\n",
                        optarg);
                return 1;
            }
            break;
        case 'W':
            if (llb_parse_time_limit(optarg, &js.run_limit) < 0) {
                fprintf(stderr, "bsub: --time: invalid limit '%s'\n", optarg);
                return 1;
            }
            break;
        case 'w':
            if (llb_parse_dependency(optarg) < 0) {
                fprintf(stderr, "bsub: --dependency: invalid expression '%s'\n",
                        optarg);
                return 1;
            }
            js.depend_cond = optarg;
            break;
        case 'h':
            usage(stdout);
            return 0;
        case 'V':
            fprintf(stdout, "%s\n", LAVALITE_VERSION_STR);
            return 0;
        default:
            usage(stderr);
            return 1;
        }
    }

    /* --nhosts and --machines are mutually exclusive */
    if (js.num_hosts > 0 && js.machines != NULL) {
        fprintf(stderr,
                "bsub: --nhosts and --machines are mutually exclusive\n");
        return 1;
    }

    if (js.machines != NULL) {
        char dup[256];
        if (machines_dup(js.machines, dup, sizeof(dup))) {
            fprintf(stderr, "bsub: --machines: host %s listed twice\n", dup);
            return 1;
        }
        js.num_hosts = count_machines(js.machines);
    }

    /* --gpu-model requires --gpus */
    if (js.gpu_model != NULL && js.num_gpus == 0) {
        fprintf(stderr, "bsub: --gpu-model requires --gpus\n");
        return 1;
    }

    /* begin must be before terminate */
    if (js.begin_time > 0 && js.term_time > 0) {
        if (js.begin_time >= js.term_time) {
            fprintf(stderr, "bsub: --begin must be before --terminate\n");
            return 1;
        }
    }

    js.command = build_command(argc, argv, optind);
    if (js.command == NULL) {
        fprintf(stderr, "bsub: no command specified\n");
        usage(stderr);
        return 1;
    }

    rc = llb_submit(&js, &job_id);
    if (rc != 0) {
        fprintf(stderr, "Job not submitted");
        if (errno != 0)
            fprintf(stderr, ": %m");
        fprintf(stderr, "\n");
        free(js.command);
        free(js.tokenpool);
        return 1;
    }

    /* without --queue mbd picks LL_DEFAULT_QUEUE, its name is not in
     * the submit reply
     */
    if (js.queue != NULL)
        fprintf(stdout, "Job <%ld> is submitted to queue <%s>.\n", job_id,
                js.queue);
    else
        fprintf(stdout, "Job <%ld> is submitted to the default queue.\n",
                job_id);

    free(js.command);
    free(js.tokenpool);
    return 0;
}
