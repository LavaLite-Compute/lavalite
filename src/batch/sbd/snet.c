/*
 * Copyright (C) LavaLite Contributors
 * GPL v2
 */

#include <string.h>
#include <syslog.h>
#include <assert.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include "base/lib/auth.h"
#include "base/lib/ll.conf.h"
#include "base/lib/ll.syslog.h"
#include "base/lib/ll.channel.h"
#include "batch/sbd/sbd.h"
#include "batch/lib/rpc.h"

static void sbd_host_ncpus(void);

static int32_t sbd_enqueue_payload(int chan_id, struct protocol_header *hdr,
                                   void *payload, size_t siz,
                                   bool_t (*xdr_func)(XDR *, void *))
{
    struct chan_buffer *buf;
    XDR xdrs;

    if (chan_alloc_buf(&buf, siz) < 0) {
        LL_ERR("chan_alloc_buf failed op=%d siz=%zu", hdr->operation,
               siz);
        return -1;
    }

    xdrmem_create(&xdrs, buf->data, siz, XDR_ENCODE);

    if (!ll_encode_msg(&xdrs, (char *) payload, xdr_func, hdr)) {
        LL_ERRX("ll_encode_msg failed op=%d", hdr->operation);
        xdr_destroy(&xdrs);
        chan_free_buf(buf);
        return -1;
    }

    buf->len = (size_t) xdr_getpos(&xdrs);
    xdr_destroy(&xdrs);

    /* mbd verifies every message from sbd */
    if (auth_sign_msg(buf->data, buf->len, AUTH_KEY_DAEMON) < 0) {
        LL_ERR("auth_sign_msg failed op=%d", hdr->operation);
        chan_free_buf(buf);
        return -1;
    }

    if (chan_enqueue(chan_id, buf) < 0) {
        LL_ERR("chan_enqueue failed op=%d len=%d", hdr->operation,
               (int) buf->len);
        chan_free_buf(buf);
        return -1;
    }

    if (chan_set_write_interest(chan_id, sbd_efd, 1) < 0) {
        LL_ERR("chan_set_write_interest failed");
        chan_free_buf(buf);
        return -1;
    }

    return 0;
}

// Create a permanent channel to mbd, then switch it to nonblocking I/O.
int sbd_mbd_connect(void)
{
    int port;
    ll_atoi(ll_params[LL_MBD_PORT].val, &port);

    sbd_mbd_chan = chan_tcp_client();
    if (sbd_mbd_chan < 0) {
        LL_ERR("failed to get channel to mbd");
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    get_host_addrv4(&mbd_node, &addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t) port);

    // 3s: datacenter LAN; if mbd doesn't answer it's down
    if (chan_connect(sbd_mbd_chan, &addr, 3) < 0) {
        LL_ERR("cannot connect to mbd on chan=%d", sbd_mbd_chan);
        if (errno == EPROTO)
            LL_ERR("rejected TCP self-connect while connecting to mbd");
        sbd_chan_shutdown(sbd_mbd_chan);
        sbd_mbd_chan = -1;
        return -1;
    }

    /* sbd sends nothing while idle, so a dead link or mbd host would
     * go unnoticed: keepalive probes after 60s of silence, 3 every
     * 10s, and unacked data is given up after 90s. Either way the
     * socket errors out, sbd drops the link and reconnects.
     */
    int s = chan_sock(sbd_mbd_chan);
    int on = 1;
    int idle = 60;
    int intvl = 10;
    int cnt = 3;
    unsigned int user_timeout = 90 * 1000;

    if (setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) < 0
        || setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) < 0
        || setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)) < 0
        || setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt)) < 0
        || setsockopt(s, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout,
                      sizeof(user_timeout)) < 0)
        LL_ERR("setsockopt keepalive on mbd socket failed");

    // Now we set the socket as non blocking for all our
    // communication with mbd
    if (io_non_block(chan_sock(sbd_mbd_chan)) < 0) {
        LL_ERR("failed to set mbd socket nonblocking");
        sbd_chan_shutdown(sbd_mbd_chan);
        sbd_mbd_chan = -1;
        return -1;
    }

    struct epoll_event ev = {.events = EPOLLIN,
                             .data.u32 = (uint32_t) sbd_mbd_chan};

    if (epoll_ctl(sbd_efd, EPOLL_CTL_ADD, chan_sock(sbd_mbd_chan), &ev) < 0) {
        LL_ERR("epoll_ctl() failed to add mbd connection to epoll");
        sbd_chan_shutdown(sbd_mbd_chan);
        sbd_mbd_chan = -1;
        return -1;
    }
    LL_INFO("connected to mbd chan=%d", sbd_mbd_chan);

    return sbd_mbd_chan;
}

void sbd_mbd_link_down(void)
{
    if (sbd_mbd_chan >= 0)
        chan_close(sbd_mbd_chan);

    sbd_mbd_chan = -1;

    struct ll_list_entry *e;
    for (e = sbd_job_list.head; e; e = e->next) {
        struct sbd_job *job = (struct sbd_job *) e;

        job->reply_last_send = job->finish_last_send = 0;
        // Write the latest job state
        if (sbd_job_state_write(job) < 0) {
            LL_ERRX("job=%ld state write failed", job->job_id);
            sbd_fatal(SBD_FATAL_STORAGE);
        }
    }

    LL_ERRX("mbd link down: cleared pending sent flags for resend and state");
}

// Check if mbd is connected
bool_t sbd_mbd_link_ready(void)
{
    return (sbd_mbd_chan >= 0);
}

int sbd_register(void)
{
    if (!sbd_mbd_link_ready())
        return -1;

    char host[MAXHOSTNAMELEN];

    if (gethostname(host, sizeof(host)) < 0) {
        LL_ERR("cannot get local hostname: %m");
        abort();
    }

    /*
     * Sim mode: --simulator name overrides gethostname.
     */
    if (sim_name[0] != 0)
        ll_strlcpy(host, sim_name, MAXHOSTNAMELEN);

    struct wire_sbd_register reg;
    memset(&reg, 0, sizeof(reg));
    ll_strlcpy(reg.hostname, host, sizeof(reg.hostname));

    if (sbd_send_msg(BATCH_SBD_REGISTER, MBD_OK, &reg, LL_BUFSIZ_1K,
                     (bool_t(*)(XDR *, void *)) xdr_wire_sbd_register) < 0) {
        LL_ERR("sbd on host=%s registration failed", host);
        return -1;
    }

    LL_INFO("sbd registered I am host=%s", host);

    return 0;
}

void sbd_chan_shutdown(int chan_id)
{
    epoll_ctl(sbd_efd, EPOLL_CTL_DEL, chan_sock(chan_id), NULL);
    chan_close(chan_id);
}

// the chan_id in input is the channel we have opened with mbatchd
//
int sbd_mbd_route(int chan_id)
{
    struct chan_data *chan = &channels[chan_id];

    if (chan->chan_events == CHAN_EPOLLERR) {
        LL_ERRX("lost connection with mbd on channel=%d socket err=%d", chan_id,
                chan_sock_error(chan_id));
        sbd_mbd_link_down();
        return -1;
    }

    if (chan->chan_events != CHAN_EPOLLIN) {
        // channel is not ready
        return 0;
    }

    // Get the packet header from the channel first
    struct chan_buffer *buf;
    if (chan_dequeue(chan_id, &buf) < 0) {
        LL_ERR("chan_dequeue() failed");
        return -1;
    }

    if (!buf || buf->len < PACKET_HEADER_SIZE) {
        LL_ERR("short header from mbd on channel=%d: len=%d", chan_id,
               buf ? buf->len : 0);
        chan_free_buf(buf);
        sbd_mbd_link_down();
        return -1;
    }

    XDR xdrs;
    struct protocol_header hdr;
    // Allocate the buffer data based on what was sent
    xdrmem_create(&xdrs, buf->data, buf->len, XDR_DECODE);
    if (!xdr_pack_hdr(&xdrs, &hdr)) {
        LL_ERR("xdr_pack_hdr failed");
        xdr_destroy(&xdrs);
        return -1;
    }

    if (auth_verify_msg(buf->data, buf->len, AUTH_KEY_DAEMON) < 0) {
        LL_ERR("failed validate message opcode=%s from=%s",
               batch_op_str(hdr.operation), chan_addr_str(chan_id));
        xdr_destroy(&xdrs);
        chan_free_buf(buf);
        sbd_mbd_link_down();
        return -1;
    }

    LL_DEBUG("mbd requesting operation=%s", batch_op_str(hdr.operation));

    // sbd handler
    switch (hdr.operation) {
    case BATCH_NEW_JOB:
        // a new job from mbd has arrived
        sbd_job_new(&xdrs);
        break;
    case BATCH_NEW_JOB_REPLY_ACK:
        // this indicate the ack of the previous job_reply
        // has reached the mbd who logged it in manifest
        // we can send a new event sbd_enqueue_execute
        sbd_job_new_reply_ack(&xdrs);
        break;
    case BATCH_JOB_FINISH_ACK:
        sbd_job_finish_ack(&xdrs);
        break;
    case BATCH_SBD_JOB_SIGNAL:
        sbd_job_signal(&xdrs);
        break;
    case BATCH_SBD_REGISTER_ACK:
        sbd_register_ack(&xdrs);
        break;
    default:
        LL_ERRX("unknown protocol operation=%s on chan=%d",
                batch_op_str(hdr.operation), chan_id);
        sbd_mbd_link_down();
        break;
    }

    xdr_destroy(&xdrs);
    chan_free_buf(buf);

    return 0;
}

void sbd_register_ack(XDR *xdrs)
{
    struct wire_sbd_register reg_ack;
    memset(&reg_ack, 0, sizeof(struct wire_sbd_register));

    if (!xdr_wire_sbd_register(xdrs, &reg_ack)) {
        LL_ERR("xdr_wire_sbd_register decode failed");
        sbd_mbd_link_down();
        return;
    }

    LL_DEBUG("enter jobs=%d", reg_ack.num_jobs);

    if (reg_ack.num_jobs == 0)
        LL_INFO("no jobs registered on this host");

    for (int i = 0; i < reg_ack.num_jobs; i++) {
        struct wire_sbd_job *wj = &reg_ack.jobs[i];

        struct sbd_job *job = sbd_job_lookup(wj->job_id);
        if (job == NULL) {
            if (sbd_enqueue_job_missing(wj->job_id) < 0)
                sbd_fatal(SBD_FATAL_ENQUEUE);
            continue;
        }

        if (job->pid <= 0) {
            LL_ERRX("register: invariant violation: job=%ld exists but pid=%d",
                    job->job_id, (int) job->pid);
            sbd_fatal(SBD_FATAL_INVARIANT);
            /* not reached */
        }

        if (wj->pid > 0) {
            if (wj->pid != job->pid) {
                LL_ERRX("register: pid mismatch job=%ld mbd_pid=%d sbd_pid=%d",
                        wj->job_id, (int) wj->pid, (int) job->pid);
                sbd_fatal(SBD_FATAL_INVARIANT);
                /* not reached */
            }
            LL_INFO("mbd got the pid job=%ld pid=%d pid_acked=%d", job->job_id,
                    job->pid, job->pid_acked);
            continue;
        }

        /* wj->pid == 0: mbd lost pid, force resend */
        LL_INFO("mbd missing pid job=%ld sbd_pid=%d pid_acked=%d", wj->job_id,
                job->pid, job->pid_acked);
        job->pid_acked = 0;
        job->reply_last_send = 0;
    }

    /* The list from mbd is every job running on this host. A job sbd
     * holds that is not in it and not finished is gone on the mbd side:
     * killed by bkill -s 9 or bservices -d while this sbd was
     * disconnected. Kill it now, its finish follows as usual and mbd
     * acks it, see mbd_job_finish().
     */
    struct ll_list_entry *e;
    for (e = sbd_job_list.head; e; e = e->next) {
        struct sbd_job *job = (struct sbd_job *) e;

        if (job->end_time > 0)
            continue;

        int listed = 0;
        for (int i = 0; i < reg_ack.num_jobs; i++) {
            if (reg_ack.jobs[i].job_id == job->job_id) {
                listed = 1;
                break;
            }
        }
        if (listed)
            continue;

        LL_ERRX("job=%ld pid=%d not running in mbd, killing it",
                job->job_id, (int) job->pid);
        int cc = job_signal(job, SIGKILL);
        if (cc != 0)
            LL_ERRX("job=%ld kill failed: %s", job->job_id, strerror(cc));
    }

    free(reg_ack.jobs);

    sbd_host_ncpus();
}

/*
 * sbd_host_ncpus - ask mbd the NCPU of this host, as bhosts does: sbd
 * is a client of mbd like any command. At every register, so a new
 * llb.hosts reaches sbd with the mbd restart that reads it. The cpu
 * pinning depends on it, see cgroup_cpuset_host().
 *
 * The library keeps its connection to mbd open between calls, after
 * an mbd restart the first call fails on the old one and the second
 * connects again. Still failing: keep what we had.
 */
static void sbd_host_ncpus(void)
{
    char host[MAXHOSTNAMELEN];
    if (sbd_host_name(host, sizeof(host)) < 0)
        return;

    int32_t n = 0;
    struct host_info *h = llb_host_info(&n);
    if (h == NULL)
        h = llb_host_info(&n);
    if (h == NULL) {
        LL_ERR("host=%s cannot get NCPU from mbd", host);
        return;
    }

    int ncpus = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(h[i].name, host) == 0) {
            ncpus = h[i].total_cpu;
            break;
        }
    }
    llb_free_host_info(h, n);

    if (ncpus < 0) {
        LL_ERRX("host=%s not in the mbd host list", host);
        return;
    }

    cgroup_cpuset_host(ncpus);
}

int sbd_send_msg(int32_t op, int32_t status, void *payload, size_t siz,
                 bool_t (*xdr_func)(XDR *, void *))
{
    struct protocol_header hdr;

    init_protocol_header(&hdr);
    hdr.operation = op;
    hdr.status = status;

    int cc = sbd_enqueue_payload(sbd_mbd_chan, &hdr, payload, siz, xdr_func);
    if (cc < 0) {
        LL_ERR("sbd_enqueue_payload failed closing chan=%d to mbd",
               sbd_mbd_chan);
        sbd_mbd_link_down();
        return -1;
    }

    return 0;
}
