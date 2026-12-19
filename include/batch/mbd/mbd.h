// Copyright (C) LavaLite Contributors
// GPL V2
#pragma once

#include "base/lib/ll.protocol.h"
#include "batch/lib/rpc.h"
#include "batch/lib/wire.h"
#include "base/lib/ll.bufsiz.h"
#include "base/lib/ll.sys.h"
#include "base/lib/ll.hash.h"
#include "base/lib/ll.host.h"
#include "base/lib/ll.syslog.h"
#include "base/lib/ll.list.h"
#include "base/lib/ll.channel.h"
#include "batch/lib/log.h"
#include "batch/lib/dependency.h"

#include "llbatch.h"

enum job_list_id {
    JOB_LIST_PEND,
    JOB_LIST_RUN,
    JOB_LIST_FINISH,
    JOB_LIST_ORPHAN, /* frozen, see replay_mark_orphans() */
};

/* The job on one of its hosts: its cgroup there. The rank is the index
 * in run_hosts[]. A job of one host, or started on its first host only,
 * has rank 0.
 */
struct job_rank {
    pid_t pid;                  /* 0: no pid from that host yet */
    enum rank_end end;          /* RANK_END_NONE while running there */
    int32_t exit_status;        /* wait status the host reported */
    time_t fork_time;
    time_t end_time;
    struct job_res_usage usage; /* what its cgroup used */
};


// mbd_die exit value
enum mbd_exit {
    MBD_EXIT_CONF = 200,
    MBD_EXIT_NET = 201,
    MBD_EXIT_EVENTS = 202,
    MBD_EXIT_JOBS = 203,
    MBD_EXIT_MEM = 204,
    MBD_EXIT_FATAL = 205,
};

struct mbd_manager {
    uid_t uid;
    gid_t gid;
};

/* one pool request, parsed from wire tokenpool string at job_register time */
struct job_token {
    struct ll_list_entry ent;
    char name[LL_BUFSIZ_64];
    int count;
};

/* what the user requested at submit time */
struct job_resources {
    int32_t num_cpus;
    int32_t num_hosts;
    int32_t num_gpus;
    char gpu_model[LL_BUFSIZ_256];
    uint64_t mem_mb;
    uint64_t storage_mb;
    int32_t wall_seconds;
    char machines_str[LL_BUFSIZ_4K];
    struct ll_hash machines;
    char tokenpool_str[LL_BUFSIZ_256];
    struct ll_list tokens;
};

/* full definition below, after struct service_data */
struct service_instance;

struct job_data {
    struct ll_list_entry ent;
    int64_t job_id;
    uid_t uid;
    gid_t gid;
    pid_t pid; /* job pid as reported by sbd */
    char user[LL_BUFSIZ_64];
    int state;
    int exit_status;
    int priority;
    time_t submit_time;   /* bsub received                      */
    time_t dispatch_time; /* mbd sent BATCH_NEW_JOB to sbd      */
    time_t fork_time;     /* sbd forked, pid received by mbd    */
    time_t pid_wait_time; /* waiting for the pid since, not logged,
                           * set at dispatch and at sbd register,
                           * 0 once the pid is received
                           */
    time_t end_time;      /* job exited (DONE or EXIT)          */
    time_t susp_time;
    time_t unknown_time;
    time_t begin_time;
    time_t term_time;   /* absolute deadline, enforced by sbd      */
    time_t signal_time;
    int32_t run_limit;  /* seconds, enforced by mbd, 0 = none      */
    time_t run_start;   /* first fork_time, kept across relocations,
                         * the run limit counts from here
                         */
    struct mbd_queue *queue;
    char project[LL_BUFSIZ_256];
    char name[LL_BUFSIZ_64];
    uint32_t flags;
    enum job_list_id list_id;
    enum pend_reason pend_reason;
    struct ll_list deps;
    char depend_cond[LL_BUFSIZ_4K]; /* raw text, for compaction rewrite */
    int32_t
        dep_refcnt; /* pending jobs whose deps still reference this job_id */
    int deps_done;  /* dependency consumed at first dispatch, never
                     * evaluated again, see job_deps_release()
                     */
    struct job_resources res; /* requested at submit */
    int run_nhosts;           /* the number of hosts where the job will run */
    struct mbd_host **run_hosts;
    /* one per host, parallel to run_hosts[], allocated with it, see
     * job_ranks_alloc(). A job on every host uses them all, any other
     * job rank 0.
     */
    struct job_rank *ranks;
    enum job_end ending;
    int ending_rank;
    time_t ending_time;
    struct job_res_usage usage; /* cpu summed, memory and swap the peak
                                 * of any host
                                 */
    char gpu_assigned[LL_BUFSIZ_64];
    int64_t array_id;    /* 0 = ordinary job */
    int32_t array_index; /* valid only when array_id != 0 */
    int32_t array_start;
    int32_t array_end;
    int32_t array_stride;
    /* head only (array_id == job_id): elements not yet finished.
     * Blocks compaction from purging the head while > 0 — see
     * job_move_list()/events_rebuild(). Zero on ordinary jobs.
     */
    int32_t array_element_cnt;
    /* NULL for ordinary jobs. Set by service_start_instance() right
     * after job_prepare(), before job_commit(). Same job_id/job_data
     * is reused across service restarts, so this never needs
     * updating once set -- see service_instance.job_id instead.
     */
    struct service_instance *svc_inst;
};

struct gpu_id {
    int id;     /* CUDA device index */
    int in_use; /* 0 = free, 1 = in use */
};

/*
 * GPU resource block for a host.
 * count/free track total vs available for fast scheduling checks.
 * ids[] holds per-device state for assignment at dispatch time.
 */
struct mbd_gpu {
    struct ll_list_entry ent;
    char gpu_model[LL_BUFSIZ_64]; /* A100, H100, etc. */
    char gpu_ids[LL_BUFSIZ_64];   /* raw ids string, for logging */
    int count;                    /* total configured */
    /* expanded device indices with in_use tracking */
    struct gpu_id ids[LL_BUFSIZ_64];
};

/*
 * Host resource capacities and current availability.
 * total_* is configured (llb.hosts), free_* is updated from sbd heartbeat.
 * used_* is derivable as total - free, computed at display/event time.
 * total_gpu/free_gpu are aggregates for fast scheduling checks;
 * gpu_list is walked only when a specific gpu_model is requested.
 */
struct host_resources {
    int total_cpu;
    int free_cpu;
    uint64_t total_mem_mb;
    int64_t free_mem_mb;      /* < 0: capacity lowered under running jobs */
    uint64_t total_storage_mb;
    int64_t free_storage_mb;
    struct mbd_gpu gpu;
};

/* runtime state of a connected execution host */
struct mbd_host {
    struct ll_list_entry ent;
    struct ll_host net;        /* resolved network identity */
    struct host_resources res; /* capacity + availability + gpu_list */
    int host_idx;              /* dense index assigned at conf_init */
    int state;
    int candidate; /* set by mark_candidates() each sched cycle */
    int exclusive; /* host is exclusively allocated */
    int num_jobs;
    int num_run;
    int num_susp;
    int sbd_chan;      /* -1 if not connected */
    int num_cpus_used; /* CPUs consumed by running jobs on this host */
    time_t taint_time; /* HOST_TAINTED set at, 0 if not tainted */
    int stale;         /* not in the config, built by replay for jobs
                        * that reference it, never registers an sbd
                        */
};

struct mbd_queue {
    struct ll_list_entry ent;
    char name[LL_BUFSIZ_64];
    char description[LL_BUFSIZ_4K];
    char hosts_spec[LL_BUFSIZ_4K];
    char users[LL_BUFSIZ_4K];
    int priority;
    int max_jobs; /* max concurrent jobs, -1 = unlimited */
    int user_max_cpus; /* max CPUs one user's jobs hold, -1 = unlimited */
    int num_jobs;
    int num_pend;
    int num_run;
    int num_susp;
    int num_held;
    int state;
    int num_cpus_used;        /* CPUs consumed by running jobs in this queue */
    int num_hosts_used;       /* distinct exec hosts in use by running jobs  */
    struct ll_hash host_hash; /* expanded host membership, keyed by hostname */
    struct ll_hash
        user_hash; /* expanded user membership, empty = all allowed */
    int stale;     /* not in the config, built by replay for jobs that
                    * reference it, never dispatches
                    */
};

struct mbd_group {
    struct ll_list_entry ent;
    char name[LL_BUFSIZ_64];
    int num_members;
    char members[LL_BUFSIZ_1K]; /* space-separated */
};

/*
 * Named countable resource — jobs consume N tokens on dispatch,
 * return them on finish. Configured in llb.hosts Begin TokenPool.
 */
struct mbd_token_pool {
    struct ll_list_entry ent;
    char name[LL_BUFSIZ_64];
    int total;
    int free;
};

#define JOB_BUCKETS 10
#define SCHED_PLAN_MAX 1024
#define SCHED_TIMER 2
/* seconds a connected sbd has to report the pid of a dispatched job,
 * also the period of the check
 */
#define PID_TIMEOUT 20
/* seconds a host stays tainted after its sbd rejected a job */
#define TAINT_TIME 60
/* seconds between checks of the finished job threshold */
#define MANIFEST_CHECK_TIME 300

struct sched_plan {
    struct mbd_host *hosts[SCHED_PLAN_MAX]; /* hosts[0] is exec host */
    int nhosts;
};

// Pending reason and their priority order
struct pend_diag {
    int not_ready;
    int queue_closed;
    int no_token;
    int not_in_queue;
    int no_hosts;
    int no_gpus;
    int gpu_model;
    int exclusive;
    int no_mem;
    int no_storage;
    int no_cpus;
    int host_overflow;
};

enum service_restart {
    LL_SERVICE_RESTART_ALWAYS,
    LL_SERVICE_RESTART_NEVER
};

/*
 * One service definition, as loaded from llb.services (one entry per
 * Begin Service block). This is configuration state only — running
 * instances (svc_id, external port, backing job_id, run_host) are
 * tracked separately by service.c's own registry, not here.
 */
struct service_data {
    struct ll_list_entry ent;    /* linkage in service_list, must be first */
    char name[LL_BUFSIZ_64];
    char command[LL_BUFSIZ_1K]; /* full command line, run by sh */
    int port;
    int32_t run_limit;           /* RUNLIMIT seconds, 0 = none */
    char queue[LL_BUFSIZ_64];
    enum service_restart restart;
    char token_env[LL_BUFSIZ_64]; /* TOKEN_ENV: env name the app reads its
                                   * token from, empty means no token
                                   */
    struct ll_list instances;    /* active instances of this service */
    int stale;                   /* not in the config, built by replay */
};

struct service_instance {
    struct ll_list_entry ent;    /* linkage in service_data.instances */
    struct service_data *svc;    /* owning service definition */
    uid_t uid;                   /* the userid running the service */
    int port;    /* external port on run_host, picked by sbd and recorded
                  * from BATCH_NEW_JOB_REPLY, reset to 0 on restart
                  */
    int64_t job_id;
    char run_host[LL_BUFSIZ_64];  /* set at RUNNING, reset on restart */
    char token[LL_BUFSIZ_64];     /* per instance secret, kept across
                                   * restarts, logged in JOB_NEW
                                   */
    int chan_id;    /* client waiting on the deferred BATCH_SERVICE_START_ACK,
                     * -1 once acked, after restart and after replay
                     */
    struct wire_job_submit pend_ws;
    struct protocol_header pend_hdr;
    enum svc_status status;
};

extern int64_t job_id_seq;
extern struct ll_hash job_id_hash;

extern struct ll_list pend_jobs_list;
extern struct ll_list run_jobs_list;
extern struct ll_list finish_jobs_list;
extern struct ll_list orphan_jobs_list;

extern struct ll_list host_list;
extern struct ll_hash host_name_hash;
extern struct ll_hash host_addr_hash;

extern struct ll_hash sbd_chan_hash;

extern struct ll_list group_list;
extern struct ll_hash group_name_hash;

extern struct ll_list token_pool_list;
extern struct ll_hash token_pool_name_hash;

extern struct ll_list queue_list;
extern struct ll_hash queue_name_hash;

extern struct ll_list service_list;

extern struct mbd_manager mbd_mgr;
extern int chan_mbd;
extern int mbd_efd;
extern uint16_t mbd_port;
extern int sched_timer;
extern int chan_timer;
extern char jobs_dir[];
extern int assert_counters;
extern int max_array_cnt;

// main.c
void mbd_die(enum mbd_exit);

// conf.c
int conf_init(void);
int init_manager(void);
int is_manager(uid_t);

// net.c
int network_init(void);
int mbd_accept(int);
void mbd_message(int);
int enqueue_payload(int, struct protocol_header *, void *, size_t,
                    bool_t (*xdr_func)(XDR *, void *));
int enqueue_signed(int, struct protocol_header *, void *, size_t,
                   bool_t (*xdr_func)(XDR *, void *));
int32_t enqueue_header(int, int, int);
void chan_shutdown(int);
int valid_batch_op(int);

// sched.c
void schedule(void);
int mbd_dispatch_job(struct job_data *);

// events.c
int events_init(void);
void reopen_job_events(void);
void event_job_new(const struct job_data *, const struct wire_job_submit *);
void event_job_start(const struct job_data *);
void event_job_rank_fork(const struct job_data *, int);
void event_job_rank_finish(const struct job_data *, int);
void event_job_ending(const struct job_data *);
void event_job_signal(const struct job_data *, const struct wire_job_sig *);
void event_job_finish(const struct job_data *);
void event_job_pend_susp(const struct job_data *);
void event_job_pend_resume(const struct job_data *);
void event_job_susp(const struct job_data *);
void event_job_resume(const struct job_data *);
void maybe_rebuild_manifest(void);
void event_job_move(const struct job_data *, const char *);
void event_job_priority(const struct job_data *, int32_t);
void event_job_pend(const struct job_data *);

// dispatch.c
int jobs_info(XDR *, int, const struct protocol_header *);
int mbd_sbd_register(XDR *, int);
int hosts_info(XDR *, int);
int queues_info(XDR *, int);
int host_group_info(XDR *, int);
int tokens_info(XDR *, int);
int service_start(XDR *, int, const struct protocol_header *);
int services_info(XDR *, int, const struct protocol_header *);
int service_delete(XDR *, int, const struct protocol_header *);

// admin.c
int host_admin(XDR *, int, const struct protocol_header *);
int queue_admin(XDR *, int, const struct protocol_header *);

// job.c
void job_register(XDR *, int, const struct protocol_header *);
struct job_data *job_prepare(struct wire_job_submit *, const struct wire_job_script *,
                             const struct protocol_header *, int *);
void job_commit(struct job_data *, struct wire_job_submit *);
int job_move(XDR *, int, const struct protocol_header *);
int job_priority(XDR *, int, const struct protocol_header *);
int jobs_signal(XDR *, int, const struct protocol_header *);
int jobs_replay(void);
void new_job_reply(XDR *, int32_t);
int job_init(void);
void mbd_job_finish(struct mbd_host *, XDR *);
void job_move_list(struct job_data *, struct ll_list *, struct ll_list *,
                   enum job_list_id);
void job_array_element_finished(struct job_data *);

struct job_data *job_find(int64_t);
struct job_data *job_find_array(int64_t, int32_t);
void job_set_list(struct job_data *, struct ll_list *, enum job_list_id);

int machines_hash_populate(struct ll_hash *, const char *);
void mbd_job_signal_reply(struct mbd_host *, XDR *, struct protocol_header *);
char *job_state_str(int);
void token_alloc(const struct job_data *);
void token_pool_release(const struct job_data *);
void job_free(struct job_data *);
void job_id_seq_write(void);
int gpu_ids_count_free(const struct mbd_gpu *);
int gpu_ids_mark_free(struct mbd_gpu *, int);
int gpu_ids_mark_inuse(struct mbd_gpu *, int);
void reset_host_resources(struct job_data *);
int job_dep_satisfied(const struct job_data *);
void job_deps_hold(struct job_data *);
void job_deps_release(struct job_data *);
void job_replay_deps(struct job_data *, const char *);
int job_parse_tokens(struct job_data *, const char *, int);
int signal_pending_job(struct job_data *, const struct wire_job_sig *);
int signal_running_job(struct job_data *, const struct wire_job_sig *);
int kill_running_job(struct job_data *, struct wire_job_sig *);
int job_time_expired(const struct job_data *, time_t);
void job_expire_pending(struct job_data *);
void jobs_run_limit_check(void);
void jobs_pid_timeout_check(void);

// sbd.c
int32_t mbd_sbd_route(struct mbd_host *);
int mbd_sbd_disconnect(struct mbd_host *);
void mbd_new_job_reply(struct mbd_host *, XDR *, struct protocol_header *);
void mbd_job_missing(struct mbd_host *, XDR *);
void job_reply_ack(struct mbd_host *, int64_t);
void job_finish_ack(struct mbd_host *, int64_t);
void job_end(struct job_data *, int, const struct wire_job_finish *);
void job_requeue(struct job_data *);
void host_taint(struct mbd_host *, int64_t);
int job_sbd_rank(const struct job_data *, const struct mbd_host *);
int job_hosts_connected(const struct job_data *);

/* everyhost.c, bsub --every-host */
int job_every_host(const struct job_data *);
int job_ranks_alloc(struct job_data *);
int job_ranks_forked(const struct job_data *);
int job_ranks_done(const struct job_data *);
int every_host_rank(const struct job_data *, const struct mbd_host *);
void job_ranks_free(struct job_data *);
void job_ranks_reset(struct job_data *);
void job_rank_done(struct job_data *, int, enum rank_end, int32_t,
                   const struct wire_job_finish *);
void every_host_reply(struct job_data *, struct mbd_host *,
                      const struct wire_job_reply *, int);
void every_host_finish(struct job_data *, struct mbd_host *,
                       const struct wire_job_finish *);
void every_host_missing(struct job_data *, struct mbd_host *);
int every_host_signal(struct job_data *, const struct wire_job_sig *);
void every_host_pid_timeout(struct job_data *, time_t);

// debug counters
void mbd_assert_counters(void);

// admin.c
int host_admin(XDR *, int, const struct protocol_header *);
void host_state_write(const struct mbd_host *);
int host_state_init(void);
int queue_admin(XDR *, int, const struct protocol_header *);
void queue_state_write(const struct mbd_queue *);
int queue_state_init(void);

// service.c
int service_start_instance(const struct protocol_header *, int,
                           const struct wire_svc_start *);
int service_collect_info(uid_t, int, struct wire_svc_info **);
int service_delete_instance(uid_t, int64_t, const char *, int32_t);
void service_job_running(struct job_data *, struct mbd_host *, int32_t);
int service_instance_finish(struct service_instance *);
void service_pending_finished(struct service_instance *);
struct service_data *svc_find_by_name(const char *);
int job_is_service(const struct job_data *);
void service_invalidate_chan(int);
