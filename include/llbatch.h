/*
 * Copyright (C) LavaLite Contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 */
#pragma once

/* -----------------------------------------------------------------------
 * Job state
 * -----------------------------------------------------------------------
 */
enum job_state {
    JOB_PENDING = 1, /* waiting for dispatch */
    JOB_HELD,        /* pending and held (bsub -H or STOP before dispatch) */
    JOB_RUNNING,     /* accepted by SBD and executing */
    JOB_SUSPENDED,   /* execution suspended on SBD */
    JOB_EXITED,      /* finished with non-zero exit status */
    JOB_DONE,        /* finished successfully */
    JOB_ORPHAN,      /* reporting state: the job references a queue,
                      * service, host or token pool missing from the
                      * config, it is frozen until the config is fixed */
    JOB_UNKNOWN,     /* SBD unavailable, actual state cannot be determined */
    JOB_ENDING,      /* reporting state: a job on every host, RUN, mbd
                      * decided it ends and waits for every host to
                      * report its finish */
};

/* These are the classical unix job exit status values
 */
#define JOB_SUCCESS 0
#define JOB_FAILURE 1
enum pend_reason {
    PEND_NONE,
    PEND_JOB_NOT_READY,
    PEND_QUEUE_CLOSED,
    PEND_TOKENS,
    PEND_NO_HOSTS,
    PEND_NOT_ENOUGH_CPUS,
    PEND_NOT_ENOUGH_MEM,
    PEND_NOT_ENOUGH_STORAGE,
    PEND_NOT_ENOUGH_GPUS,
    PEND_GPU_MODEL,
    PEND_HOST_EXCLUSIVE,
    PEND_HOST_OVERFLOW,
    PEND_DEPEND,
    PEND_QUEUE_JOB_LIMIT,
    PEND_USER_CPU_LIMIT,
};

// Pending messages table
extern const char *pend_reason_msg[];

/* -----------------------------------------------------------------------
 * Host status
 * ----------------------------------------------------------------------- */
enum host_stat {
    HOST_OK = 0,
    HOST_UNAVAIL = 2,
};

#define HOST_CLOSED 0x01 /* admin disabled/locked — orthogonal to state */
#define HOST_TAINTED 0x04 /* sbd rejected a job, no dispatch for TAINT_TIME,
                           * cleared by time, sbd register or disconnect */

/* -----------------------------------------------------------------------
 * Structs
 * ----------------------------------------------------------------------- */
/*
 * job_submit: populated by bsub from command line options.
 * All char * fields are pointers into argv or heap; caller owns memory.
 * Zero/NULL means "not specified; use default".
 */

#define JOB_FLAG_EXCLUSIVE 0x01
#define JOB_FLAG_HOLD 0x02
#define JOB_FLAG_ARRAY 0x04
#define JOB_FLAG_SERVICE 0x08
#define JOB_FLAG_RELOCATABLE 0x10 /* may be redispatched after it finishes */
#define JOB_FLAG_EVERY_HOST 0x20  /* the job script runs on every host */
#define JOB_FLAG_TOLD_TO_END 0x40 /* sent a signal that ends it, see
                                   * every_host_signal() */

struct job_submit {
    char *name;          /* --name        */
    char *queue;         /* --queue       */
    char *machines;      /* --machines    */
    char *gpu_model;     /* --gpu-model    */
    char *depend_cond;   /* --dependency  */
    char *in_file;       /* --stdin       */
    char *out_file;      /* --stdout      */
    char *err_file;      /* --stderr      */
    char *command;       /* command [args]*/
    char *project;       /* --project     */
    char *comment;       /* --comment     */
    int32_t num_cpus;    /* --cpus        (per host) */
    int32_t num_hosts;   /* --nhosts      */
    int32_t num_gpus;    /* --gpus        (per host) */
    uint64_t mem_mb;     /* --mem         (per host) */
    uint64_t storage_mb; /* --storage     (per host) */
    char *tokenpool;     /* --pool name=N[,name=N]  */
    time_t begin_time;   /* --begin       */
    time_t term_time;    /* --terminate   */
    int32_t run_limit;   /* --time, seconds, 0 = none */
    uint32_t flags;      /* JOB_FLAG_*    */
    int32_t array_start; /* --array START-END[:STRIDE] */
    int32_t array_end;
    int32_t array_stride;
};

// llb_job_info API options
#define LLB_JOB_DONE 0x0001
#define LLB_JOB_PEND 0x0002
#define LLB_JOB_SUSP 0x0004
#define LLB_JOB_RUN 0x0008
#define LLB_JOB_HELD 0x0010

struct job_info_req {
    int64_t job_id;   /* -1 = all */
    int64_t array_id; /* 0 = not an array reference */
    int32_t array_index;
    int32_t uid;   /* -1 = all */
    int32_t flags; /* LLB_JOB_* */
};

/* runtime resource usage, reported sbd via cgroup at the end of the job
 */
struct job_res_usage {
    uint64_t mem_mb;
    uint64_t swap_mb;
    double cpu_time;
};

struct job_info {
    int64_t job_id;
    int64_t array_id;
    int32_t array_index;
    uid_t uid;
    pid_t pid;
    int32_t state;
    int32_t exit_status;
    int32_t priority;
    enum pend_reason pend_reason;
    time_t submit_time;
    time_t dispatch_time;
    time_t end_time;
    time_t susp_time;
    char *name;
    char *queue;
    char *submit_host;
    char *run_hosts;
    char *comment;
};

struct host_info {
    char *name;                /* hostname */
    int32_t state;             /* HOST_OK | HOST_UNAVAIL | HOST_CLOSED */
    int32_t total_cpu;         /* total CPUs available on host */
    int32_t free_cpu;          /* CPUs available for scheduling */
    int32_t total_gpu;         /* total GPUs available on host */
    int32_t free_gpu;          /* GPUs available for scheduling */
    uint64_t total_mem_mb;     /* total RAM in MB */
    uint64_t free_mem_mb;      /* RAM available for scheduling */
    uint64_t total_storage_mb; /* total scratch storage in MB */
    uint64_t free_storage_mb;  /* scratch storage available for scheduling */
    int32_t num_jobs;          /* total jobs: run + susp */
    int32_t num_run;           /* running jobs */
    int32_t num_susp;          /* suspended jobs */
    char *gpu_model;
    char *gpu_ids;
};

enum queue_stat {
    QUEUE_OPEN,
    QUEUE_CLOSED,
};

struct queue_info {
    char *name;        /* queue name */
    char *description; /* human readable description */
    char **hosts;      /* expanded host list */
    int32_t num_hosts;
    char **users; /* expanded user list, num_users=0 means "all" */
    int32_t num_users;
    int32_t status;         /* QUEUE_OPEN | QUEUE_CLOSED */
    int32_t priority;       /* scheduling priority, higher wins */
    int32_t max_jobs;       /* max concurrent jobs, -1 = unlimited */
    int32_t user_max_cpus;  /* max CPUs per user, -1 = unlimited */
    int32_t num_jobs;       /* total: pend + held + run + susp */
    int32_t num_pend;       /* pending jobs */
    int32_t num_held;       /* held jobs */
    int32_t num_run;        /* running jobs */
    int32_t num_susp;       /* suspended jobs */
    int32_t num_cpus_used;  /* CPUs consumed by running jobs */
    int32_t num_hosts_used; /* distinct exec hosts in use */
};

struct job_signal {
    int64_t job_id;      /* job id, or array_id when array_index != 0 */
    int32_t array_index; /* 0 = job_id is not an array element reference */
    int signal;
};

struct host_group {
    char *name;
    char *members;
};

struct token_pool_info {
    char *name;    /* pool name */
    int32_t total; /* total tokens configured */
    int32_t free;  /* tokens available */
    int32_t used;  /* total - free */
};

/* -----------------------------------------------------------------------
 * Service status
 * ----------------------------------------------------------------------- */
enum svc_status {
    SVC_PENDING,
    SVC_RUNNING,
    SVC_FINISH,
    SVC_DISP, /* reporting only: PENDING with the job dispatched, no pid */
};

struct svc_info {
    char *name;
    char *queue;
    int32_t restart_never; /* 0 RESTART=always, 1 RESTART=never */
    int32_t port;          /* PORT */
    int32_t run_limit;     /* RUNLIMIT seconds, 0 = none */
    char *token_env;       /* TOKEN_ENV, NULL if not set */
    char *command;
    int32_t num_run;       /* instance counts, all users */
    int32_t num_pend;
    int32_t num_finish;
    uint32_t ninstances;
    struct svc_instance_info *instances;
};

struct svc_instance_info {
    char *service;     /* service definition name (llb.services SERVICE_NAME) */
    uid_t uid;
    int32_t port;   /* external port */
    char *run_host; /* backing job's execution host, NULL if not running yet */
    int64_t job_id; /* backing job id */
    int32_t status;
    char *token;    /* NULL unless the caller owns the instance */
};

/* llb_hist_info flags
 */
#define LLB_HIST_ALL 0x0001

/*
 * One event in the life of a job, decoded from the event log.
 * type is EVENT_JOB_* from log.h. Fields are populated according
 * to type; unused fields are zero/NULL.
 */
struct job_event {
    int32_t type; /* EVENT_JOB_* from log.h */
    time_t event_time;
    int32_t state;        /* JOB_START, JOB_FINISH */
    int32_t exit_status;  /* JOB_FINISH */
    int32_t signal;       /* JOB_SIGNAL */
    pid_t pid;            /* JOB_RANK_FORK */
    int32_t service_port; /* JOB_RANK_FORK: 0 for batch jobs */
    int32_t rank;         /* JOB_RANK_FORK, JOB_RANK_FINISH, JOB_ENDING */
    int32_t rank_end;     /* JOB_RANK_FINISH: enum rank_end of log.h */
    int32_t reason;       /* JOB_ENDING: enum job_end of log.h */
    struct job_res_usage usage; /* JOB_RANK_FINISH: that host's usage */
    char *run_hosts;      /* JOB_START */
    char *from_queue;     /* JOB_MOVE */
    char *to_queue;       /* JOB_MOVE */
    int32_t old_priority; /* JOB_PRIORITY */
    int32_t new_priority; /* JOB_PRIORITY */
    char *gpu_assigned;   /* JOB_START: assigned CUDA device IDs */
};

/*
 * Job submission context (from JOB_NEW + submit sidecar) plus
 * the ordered sequence of events in the job's life.
 * usage is from the usage sidecar, valid after job finishes.
 */
struct job_hist_info {
    int64_t job_id;
    int64_t array_id;
    int32_t array_index;
    int32_t array_start;
    int32_t array_end;
    int32_t array_stride;
    uid_t uid;
    int32_t state; /* current state  */
    int32_t priority;
    time_t submit_time;
    int32_t num_cpus;
    int32_t num_hosts;
    int32_t num_gpus;
    uint64_t mem_mb;
    uint64_t storage_mb;
    char *username;
    char *name;
    char *queue;
    char *project;
    char *submit_host; /* submit host (where bsub was run)       */
    char *machines;    /* --machines constraint                  */
    char *cwd;
    char *command;
    char *depend_cond; /* --dependency                           */
    char *in_file;
    char *out_file;
    char *err_file;
    char *comment;
    char *gpu_model;            /* --gpu-model                             */
    char *tokenpool;            /* --pool                                 */
    time_t begin_time;          /* --begin                                */
    time_t term_time;           /* --terminate                            */
    int32_t run_limit;          /* --time, seconds                        */
    struct job_res_usage usage; /* from usage sidecar, valid after finish */
    int32_t num_events;
    struct job_event *events;
};

/* -----------------------------------------------------------------------
 * Public API
 * ----------------------------------------------------------------------- */

// bsub
int32_t llb_submit(const struct job_submit *, int64_t *);
int32_t llb_parse_array(const char *, int32_t *, int32_t *, int32_t *);
int32_t llb_parse_dependency(const char *);
int32_t llb_parse_time_limit(const char *, int32_t *);

// bjobs
struct job_info *llb_job_info(const struct job_info_req *, int32_t *);
void llb_free_job_info(struct job_info *, int32_t);

// bhosts
struct host_info *llb_host_info(int32_t *);
void llb_free_host_info(struct host_info *, int32_t);

// bmgroup
struct host_group *llb_group_info(int32_t *);
void llb_free_group_info(struct host_group *, int32_t);

// bqueues
struct queue_info *llb_queue_info(int32_t *);
void llb_free_queue_info(struct queue_info *, int32_t);

// bkill
int32_t llb_signal_job(int64_t, int32_t,
                       int32_t); /* job_id, array_index, sig */

/* btokens */
struct token_pool_info *llb_token_info(int32_t *);
void llb_free_token_info(struct token_pool_info *, int32_t);

// bservice
int32_t llb_service_start(const char *, int32_t, struct svc_instance_info *);
struct svc_info *llb_service_info(int32_t *);
void llb_free_service_info(struct svc_info *, int32_t);
int32_t llb_service_delete(int64_t, const char *, int32_t);
const char *llb_svc_status_str(int32_t);

/* admin */
int32_t llb_queue_admin(const char *, int32_t);
int32_t llb_host_admin(const char *, int32_t);

/* bhist */
struct job_hist_info *llb_hist_info(int64_t, int64_t, int32_t, uid_t,
                                    int32_t *);
void llb_free_hist_info(struct job_hist_info *, int32_t);
int llb_caller_is_admin(void);
void llb_free_hist_entry(struct job_hist_info *);

// bmove
int32_t llb_move_job(int64_t, const char *);

// bpriority
int32_t llb_priority_job(int64_t, int32_t);
const char *llb_job_state_str(int32_t);
