/*
 * Copyright (C) LavaLite Contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 */
#pragma once

#include <stdint.h>
#include <sys/types.h>
#include <sys/param.h>
#include <time.h>

#include "base/lib/ll.bufsiz.h"

#define LOG_VERSION 3

/*
 * Event types. Values are stable on disk -- do not reorder.
 */
enum event_type {
    EVENT_NULL,
    EVENT_JOB_NEW,         /* job submitted, enters PEND          */
    EVENT_JOB_START,       /* scheduler dispatched, enters RUN    */
    EVENT_JOB_RANK_FORK,   /* sbd of one host forked, pid known   */
    EVENT_JOB_SIGNAL,      /* mbd sent signal to job via sbd      */
    EVENT_JOB_FINISH,      /* job done, exit_status tells story   */
    EVENT_JOB_PEND_SUSP,   /* user suspended pending job          */
    EVENT_JOB_PEND_RESUME, /* user resumed suspended pending job  */
    EVENT_JOB_SUSP,        /* sbd suspended running job           */
    EVENT_JOB_MOVE,        /* job moved to a different queue */
    EVENT_JOB_PRIORITY,    /* job priority changed */
    EVENT_JOB_PEND,        /* dispatched job returned to pending */
    EVENT_JOB_RESUME,      /* sbd resumed suspended running job   */
    EVENT_JOB_RANK_FINISH, /* one host done: finished, rejected, lost */
    EVENT_JOB_ENDING,      /* mbd ends a job on every host early  */
    EVENT_COUNT
};

/*
 * event_rec: the record header.
 * log_read_hdr() reads one line from the file, parses the header fields,
 * and stores the unparsed remainder in rest[] for the payload reader.
 */
struct event_rec {
    int version;
    enum event_type type;
    time_t event_time;
    char rest[LL_BUFSIZ_4K]; /* unparsed payload tail */
};

/*
 * Per-event payload structs.
 * Each contains exactly the fields written by its event.
 *
 * The event_time field in each struct is the mbd clock at the moment
 * the event was received. It is set by the mbd layer (events.c / job.c)
 * before calling the log writer, never by log.c itself.
 * On read, the parsers copy rec->event_time into the struct so callers
 * have everything in one place.
 *
 * log_job_new: everything mbd needs for scheduling, display and replay.
 * Fields only needed at execution time (cwd, command, in/out/err files)
 * live in the per-job sidecar, not here.
 */
struct log_job_new {
    int64_t job_id;
    int64_t array_id;
    int32_t array_index;
    int32_t array_start;
    int32_t array_end;
    int32_t array_stride;
    uid_t uid;
    gid_t gid;
    int32_t state;
    int32_t priority;
    time_t submit_time; /* mbd clock: when submit was received  */
    time_t begin_time;  /* requested earliest start (from user) */
    time_t term_time;   /* requested deadline (from user)       */
    int32_t num_cpu;
    int32_t num_hosts;
    int32_t num_gpus;
    uint64_t mem_mb;
    uint64_t storage_mb;
    uint32_t flags;
    char username[LL_BUFSIZ_64];
    char job_name[LL_BUFSIZ_64];
    char queue[LL_BUFSIZ_64];
    char project_name[LL_BUFSIZ_64];
    char gpu_model[LL_BUFSIZ_64];
    char machines[LL_BUFSIZ_1K];
    char tokenpool[LL_BUFSIZ_256];
    char depend_cond[LL_BUFSIZ_4K];
    char service_name[LL_BUFSIZ_64];
    char service_token[LL_BUFSIZ_64];
    int32_t run_limit; /* seconds from run_start, 0 = none */
    time_t run_start;  /* first fork, kept across relocations; written
                        * by compaction, 0 in a submit record */
    int32_t deps_done; /* dependency consumed at dispatch; written by
                        * compaction, 0 in a submit record */
};

/* log_job_start: mbd dispatched the job to sbd.
 */
struct log_job_start {
    int64_t job_id;
    time_t dispatch_time;
    int nhosts;
    int cpus_per_host;
    int gpus_per_host;
    char gpu_model[LL_BUFSIZ_64];
    char gpu_assigned[LL_BUFSIZ_64]; /* assigned CUDA device IDs e.g. "0,1" */
    char run_hosts[LL_BUFSIZ_4K];        /* space-separated exec hosts */
};

/*
 * A job is its cgroup on each of its hosts. The rank of a host is its
 * index in the run hosts of JOB_START, a job of one host, or a job
 * started on its first host only, is rank 0.
 *
 * log_job_rank_fork: the sbd of one host forked the job script, its
 * pid is known. Every host of the job forked: the job runs.
 */
struct log_job_rank_fork {
    int64_t job_id;
    int32_t rank;
    int32_t job_pid;
    int32_t service_port; /* service jobs: endpoint port picked by sbd */
    time_t fork_time; /* mbd clock: set by caller before write */
};

/* how one host was done with the job */
enum rank_end {
    RANK_END_NONE = 0, /* still running there */
    RANK_END_DONE,     /* finished, exit 0 */
    RANK_END_EXIT,     /* finished, non zero */
    RANK_END_REJECT,   /* sbd rejected it, never forked */
    RANK_END_LOST,     /* sbd reported it missing */
};

/*
 * log_job_rank_finish: one host is done with the job, the usage its
 * cgroup reported, 0 for a reject or a lost job.
 */
struct log_job_rank_finish {
    int64_t job_id;
    int32_t rank;
    int32_t end; /* enum rank_end */
    int32_t exit_status;
    uint64_t mem_mb;
    uint64_t swap_mb;
    double cpu_time;
    time_t end_time; /* mbd clock: set by caller before write */
};

/* why a job on every host ends before all its hosts finished on their
 * own, see every_host_end() */
enum job_end {
    END_NONE = 0,
    END_EXIT, /* a host exited non zero: kill the others, then EXIT */
    END_PEND, /* a host rejected the job or lost it: kill the others,
               * then back to pending */
};

/*
 * log_job_ending: mbd decided a job on every host ends before all its
 * hosts finished: the host of rank failed (EXIT) or rejected or lost
 * the job (PEND). The others are killed, the job ends once every
 * host is done.
 */
struct log_job_ending {
    int64_t job_id;
    int32_t reason; /* enum job_end */
    int32_t rank;
    time_t event_time;
};

/*
 * log_job_signal: mbd sent a signal to the job via sbd or to a pending job.
 * signal_num is the Unix signal number (SIGKILL, SIGSTOP, etc.)
 */
struct log_job_signal {
    int64_t job_id;
    int32_t signal_num;
    uint32_t uid;
    uint32_t job_flags; /* JOB_FLAG_* at signal time */
    time_t signal_time; /* mbd clock: set by caller before write */
};

/*
 * log_job_finish: job is done. Complete accounting record.
 */
struct log_job_finish {
    int64_t job_id;
    uid_t uid;
    int32_t state; /* JOB_STAT_EXIT, JOB_STAT_DONE         */
    int32_t exit_status;
    time_t end_time; /* mbd clock: set by caller before write */
};

/*
 * Simple state-transition events: only job_id and the event time.
 * event_time is set by the caller before write; parsers copy it from
 * rec->event_time on read.
 */
struct log_job_pend_susp {
    int64_t job_id;
    time_t event_time;
};

struct log_job_pend_resume {
    int64_t job_id;
    time_t event_time;
};

struct log_job_susp {
    int64_t job_id;
    time_t event_time;
};

struct log_job_resume {
    int64_t job_id;
    time_t event_time;
};

struct log_job_move {
    int64_t job_id;
    time_t event_time;
    char from_queue[LL_BUFSIZ_64];
    char to_queue[LL_BUFSIZ_64];
};

struct log_job_priority {
    int64_t job_id;
    time_t event_time;
    int32_t old_priority;
    int32_t new_priority;
};

struct log_job_pend {
    int64_t job_id;
    time_t event_time;
};

/*
 * Read the record header from one line.
 * The unparsed payload tail is stored in rec->rest.
 * Returns 0 on success, -1 on EOF or parse error.
 */
int log_read_hdr(FILE *, struct event_rec *);

/* Payload parsers -- operate on rec->rest from log_read_hdr */
int log_parse_job_new(const struct event_rec *, struct log_job_new *);
int log_parse_job_start(const struct event_rec *, struct log_job_start *);
int log_parse_job_rank_fork(const struct event_rec *,
                            struct log_job_rank_fork *);
int log_parse_job_rank_finish(const struct event_rec *,
                              struct log_job_rank_finish *);
int log_parse_job_ending(const struct event_rec *, struct log_job_ending *);
int log_parse_job_signal(const struct event_rec *, struct log_job_signal *);
int log_parse_job_finish(const struct event_rec *, struct log_job_finish *);
int log_parse_job_susp(const struct event_rec *, struct log_job_susp *);
int log_parse_job_resume(const struct event_rec *, struct log_job_resume *);
int log_parse_job_pend_resume(const struct event_rec *,
                              struct log_job_pend_resume *);
int log_parse_job_pend_susp(const struct event_rec *,
                            struct log_job_pend_susp *);
int log_parse_job_move(const struct event_rec *, struct log_job_move *);
int log_parse_job_priority(const struct event_rec *, struct log_job_priority *);
int log_parse_job_pend(const struct event_rec *, struct log_job_pend *);

/* Writers -- write header + payload + newline in one call */
int log_write_job_new(FILE *, const struct log_job_new *);
int log_write_job_start(FILE *, const struct log_job_start *);
int log_write_job_rank_fork(FILE *, const struct log_job_rank_fork *);
int log_write_job_rank_finish(FILE *, const struct log_job_rank_finish *);
int log_write_job_ending(FILE *, const struct log_job_ending *);
int log_write_job_signal(FILE *, const struct log_job_signal *);
int log_write_job_finish(FILE *, const struct log_job_finish *);
int log_write_job_susp(FILE *, const struct log_job_susp *);
int log_write_job_resume(FILE *, const struct log_job_resume *);
int log_write_job_pend_resume(FILE *, const struct log_job_pend_resume *);
int log_write_job_pend_susp(FILE *, const struct log_job_pend_susp *);
int log_write_job_move(FILE *, const struct log_job_move *);
int log_write_job_priority(FILE *, const struct log_job_priority *);
int log_write_job_pend(FILE *, const struct log_job_pend *);
