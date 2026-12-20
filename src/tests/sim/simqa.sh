#!/bin/bash
# tests/sim/simqa.sh
#
# simqa.sh, simulated QA, runs the automated robustness and job lifetime
# scenarios on one box
#
# Robustness scenarios on a one box sim cluster: pid timeout, host
# taint, orphan jobs, bkill -s 9, finished job retention, a suspended
# job across mbd restarts, gpus of a multi-host job, a removed
# manifest, a finish for a reused job id, the job lifetime: a job
# lives until the last process in its cgroup exits, cpu pinning.
#
# The script builds its own config in a scratch directory, starts mbd
# as SIMQA_USER and two sim sbds, worker1 and worker2, cloned from the
# real host SIMQA_HOST, which has no sbd and stays unavail. Every
# scenario prints START with the time, then PASS or FAIL, the summary
# is at the end.
#
# Run as root: sim sbds run as root, mbd refuses to.
#   SIMQA_USER   job owner and LavaLite admin, default lavalite
#   SIMQA_HOST   real host, must resolve to the address clients
#                connect from, default localhost
#   SIMQA_BIN    build tree src/batch, default next to this script
#   SIMQA_PORT   base port, default 43124
#   SIMQA_KEEP   1 keeps the scratch directory

U=${SIMQA_USER:-lavalite}
H=${SIMQA_HOST:-localhost}
BIN=${SIMQA_BIN:-$(cd "$(dirname "$0")/../../batch" && pwd)}
P=${SIMQA_PORT:-43124}
QA=$(mktemp -d /tmp/simqa.XXXXXX)
CONF=$QA/conf
# own cgroup root: the sim job ids start at 1, under the default
# /sys/fs/cgroup/lavalite-<version> they would share the job_<id> of an
# installed sbd on this box. Each sim has its own subtree, $CG/<sim>
CG=/sys/fs/cgroup/simqa
PASS=0
FAIL=0

mkdir -p $CONF $QA/state $QA/log
cp "$(dirname "$0")/../../../etc/ll.auth.key" $CONF/ 2>/dev/null ||
    echo "simqa-test-key-0123456789abcdef" > $CONF/ll.auth.key
echo "simqa-daemon-key-0123456789abcd" > $CONF/ll.daemon.key
# requests are signed by llsign from the build tree, not installed
export LL_SIGN=$BIN/cmd/llsign

# ---------------------------------------------------------------- config

conf_ll()   # $1 threshold, $2 period
{
    cat > $CONF/ll.conf <<END
LL_CLUSTER_NAME=simqa
LL_STATE_DIR=$QA/state
LL_LOG_DIR=$QA/log
LL_LOG_MASK=LOG_DEBUG
LL_CGROUP_ROOT=$CG
LL_MBD_PORT=$P
LL_MBD_HOST=$H
LL_MBD_USER=$U
LL_DEFAULT_QUEUE=normal
LL_ASSERT_COUNTERS=1
LL_MBD_JOB_FINISH_THRESHOLD=$1
LL_MBD_JOB_FINISH_PERIOD=$2
END
}

conf_hosts()   # $1 sims, e.g. "worker1 worker2", $2 1 = with token pool
{
    local s
    {
        echo "Begin Host"
        echo "HOST_NAME CPU MEM STORAGE GPU_MODEL GPU_IDS"
        echo "$H 4 8G 10G - -"
        echo "End Host"
        if [ "$2" = 1 ]; then
            echo "Begin TokenPool"
            echo "POOL_NAME AVAILABLE"
            echo "lic 2"
            echo "End TokenPool"
        fi
        echo "Begin Sim"
        echo "NAME REAL_HOST CPU MEM STORAGE GPU_MODEL GPU_IDS"
        for s in $1; do
            echo "$s $H 4 8G 10G H100 0-1"
        done
        echo "End Sim"
    } > $CONF/llb.hosts
}

conf_queues()   # $1 hosts, $2 1 = with queue extra, $3 USER_MAX_CPUS of normal
{
    {
        printf "Begin Queue\nQUEUE_NAME = normal\nPRIORITY = 10\n"
        [ -n "$3" ] && printf "USER_MAX_CPUS = %s\n" "$3"
        printf "HOSTS = %s\nDESCRIPTION = normal\nEnd Queue\n" "$1"
        if [ "$2" = 1 ]; then
            printf "Begin Queue\nQUEUE_NAME = extra\nPRIORITY = 20\n"
            printf "HOSTS = %s\nDESCRIPTION = extra\nEnd Queue\n" "$1"
        fi
    } > $CONF/llb.queues
}

conf_full()
{
    conf_hosts "worker1 worker2" 1
    conf_queues "$H worker1 worker2" 1
}

cat > $CONF/ll.cluster.simqa <<END
Begin Cluster
ClusterName
simqa
End Cluster

Begin ClusterAdmin
Administrators
$U
End ClusterAdmin

Begin Host
Hostname Resources Master
$H (cs) y
End Hosts
END
: > $CONF/llb.services

# ---------------------------------------------------------------- daemons

as_user()
{
    su "$U" -s /bin/bash -c \
        "export LL_CONF_DIR=$CONF LL_SIGN=$LL_SIGN PATH=$BIN/cmd:\$PATH; cd /tmp; $*"
}

mbd_start()
{
    chown -R "$U" $QA
    su "$U" -s /bin/bash -c \
        "LL_CONF_DIR=$CONF $BIN/mbd/mbd >>$QA/mbd.out 2>&1 & echo \$! > $QA/mbd.pid"
    sleep 3
}

mbd_stop()
{
    kill "$(cat $QA/mbd.pid)" 2>/dev/null
    sleep 1
}

mbd_restart()
{
    mbd_stop
    mbd_start
}

sbd_start()   # $1 sim name
{
    LL_CONF_DIR=$CONF $BIN/sbd/sbd -s "$1" \
        >>$QA/sbd.$1.out 2>&1 &
    echo $! > $QA/sbd.$1.pid
    disown
}

sbd_stop()  { kill "$(cat $QA/sbd.$1.pid)" 2>/dev/null; }
sbd_crash() { kill -KILL "$(cat $QA/sbd.$1.pid)" 2>/dev/null; }
sbd_pause() { kill -STOP "$(cat $QA/sbd.$1.pid)"; }
sbd_cont()  { kill -CONT "$(cat $QA/sbd.$1.pid)"; }

# kill what is left in the simqa cgroups and remove them: at the end
# of a run, and at the start for what a kept run left behind
cg_clean()
{
    local d
    [ -d $CG ] || return 0
    for d in $CG/*/job_*; do
        [ -d "$d" ] && echo 1 > $d/cgroup.kill 2>/dev/null
    done
    sleep 1
    for d in $CG/*/job_*; do
        [ -d "$d" ] && rmdir "$d" 2>/dev/null
    done
    for d in $CG/*; do
        [ -d "$d" ] && rmdir "$d" 2>/dev/null
    done
    rmdir $CG 2>/dev/null
}

teardown()
{
    for s in worker1 worker2; do
        kill -CONT "$(cat $QA/sbd.$s.pid 2>/dev/null)" 2>/dev/null
        sbd_stop $s
    done
    mbd_stop
    pkill -u "$U" -f "sleep 9[0-9][0-9][0-9]" 2>/dev/null
    if [ "$SIMQA_KEEP" = 1 ]; then
        echo "kept $QA"
        [ -d $CG ] && echo "kept $CG"
    else
        rm -rf $QA
        cg_clean
    fi
}
trap teardown EXIT

# ---------------------------------------------------------------- helpers

pass() { echo "PASS: $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL: $1: $2"; FAIL=$((FAIL + 1)); }
skip() { echo "SKIP: $1: $2"; }

submit()   # args to bsub, prints the job id
{
    as_user bsub -o /dev/null -e /dev/null "$@" 2>&1 | grep -oP 'Job <\K[0-9]+'
}

jstate()  { as_user bjobs "$1" 2>/dev/null | awk 'NR==2 {print $3}'; }
jhost()   { as_user bjobs "$1" 2>/dev/null | awk 'NR==2 {print $6}'; }
hstate()  { as_user bhosts 2>/dev/null | awk -v h=$1 '$1 == h {print $2}'; }
hjobs()   { as_user bhosts 2>/dev/null | awk -v h=$1 '$1 == h {print $7}'; }
tused()   { as_user btokens 2>/dev/null | awk '$1 == "lic" {print $3}'; }
mlog()    { cat $QA/log/mbd.log.* 2>/dev/null; }
slog()    { cat $QA/log/$1.log.* 2>/dev/null; }
alive()   { pgrep -u "$U" -f "sleep $1\$" >/dev/null; }

wait_state()   # job state seconds
{
    for i in $(seq 1 $3); do
        [ "$(jstate $1)" = "$2" ] && return 0
        sleep 1
    done
    return 1
}

wait_host()   # host state seconds
{
    for i in $(seq 1 $3); do
        [ "$(hstate $1)" = "$2" ] && return 0
        sleep 1
    done
    return 1
}

wait_log()   # regex seconds [sbd name]
{
    for i in $(seq 1 $2); do
        if [ -n "$3" ]; then
            slog $3 | grep -qE "$1" && return 0
        else
            mlog | grep -qE "$1" && return 0
        fi
        sleep 1
    done
    return 1
}

# ---------------------------------------------------------------- scenarios

t_pid_timeout()
{
    local T=pid_timeout
    sbd_pause worker1
    local j=$(submit --machines worker1 sleep 9101)
    wait_state $j DISP 10 || { fail $T "no DISP, state=$(jstate $j)"; sbd_cont worker1; return; }
    wait_state $j UNKNOWN 60 || { fail $T "no UNKNOWN in 60s"; sbd_cont worker1; return; }
    [ "$(hstate worker1)" = unavail ] || { fail $T "host not unavail"; sbd_cont worker1; return; }
    mlog | grep -q "job=$j no pid from sbd=worker1" || { fail $T "no timeout log"; sbd_cont worker1; return; }
    sbd_cont worker1
    wait_state $j RUN 120 || { fail $T "no RUN after resume, state=$(jstate $j)"; return; }
    [ "$(jhost $j)" = 1@worker1 ] || { fail $T "moved to $(jhost $j)"; return; }
    as_user bkill -s 9 $j >/dev/null
    pass $T
}

t_pid_timeout_mbd_restart()
{
    local T=pid_timeout_mbd_restart
    sbd_pause worker1
    local j=$(submit --machines worker1 sleep 9102)
    wait_state $j DISP 10 || { fail $T "no DISP"; sbd_cont worker1; return; }
    mbd_restart
    local before=$(mlog | grep -c "job=$j no pid")
    sleep 45
    local after=$(mlog | grep -c "job=$j no pid")
    sbd_cont worker1
    [ "$before" = "$after" ] || { fail $T "timed out while sbd disconnected"; return; }
    wait_state $j RUN 120 || { fail $T "no RUN after resume, state=$(jstate $j)"; return; }
    as_user bkill -s 9 $j >/dev/null
    pass $T
}

t_taint()
{
    local T=taint
    local jd=$QA/state/sbd/worker1/jobs
    mv $jd $jd.save && touch $jd
    local j=$(submit --machines worker1 sleep 9201)
    wait_log "job=$j rejected by sbd" 15 ||
        { fail $T "no reject"; rm -f $jd; mv $jd.save $jd; return; }
    wait_host worker1 "ok|tainted" 5 ||
        { fail $T "host=$(hstate worker1)"; rm -f $jd; mv $jd.save $jd; return; }
    sleep 10    # still broken: no retry while tainted
    local n=$(mlog | grep -c "job=$j flags=.* dispatched to host=worker1")
    rm -f $jd; mv $jd.save $jd
    [ "$(jstate $j)" = PEND ] || { fail $T "job not PEND while tainted"; return; }
    [ "$n" = 1 ] || { fail $T "dispatched $n times while tainted"; return; }
    wait_host worker1 ok 75 || { fail $T "taint did not expire"; return; }
    wait_state $j RUN 15 || { fail $T "no RUN after taint, state=$(jstate $j)"; return; }
    as_user bkill -s 9 $j >/dev/null
    pass $T
}

t_kill9_running()
{
    local T=kill9_running
    local j=$(submit --machines worker1 sleep 9301)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    as_user bkill -s 9 $j >/dev/null
    [ "$(jstate $j)" = EXIT ] || { fail $T "not EXIT at once, state=$(jstate $j)"; return; }
    [ "$(hjobs worker1)" = 0 ] || { fail $T "worker1 njobs=$(hjobs worker1)"; return; }
    wait_log "job=$j finish_acked and freed" 15 worker1 || { fail $T "sbd did not free"; return; }
    alive 9301 && { fail $T "process alive"; return; }
    pass $T
}

t_kill9_disp()
{
    local T=kill9_disp
    sbd_pause worker1
    local j=$(submit --machines worker1 sleep 9302)
    wait_state $j DISP 10 || { fail $T "no DISP"; sbd_cont worker1; return; }
    as_user bkill -s 9 $j >/dev/null
    [ "$(jstate $j)" = EXIT ] || { fail $T "not EXIT"; sbd_cont worker1; return; }
    sbd_cont worker1
    wait_log "job=$j finished, pid=.* acked and discarded" 15 ||
        { fail $T "pid reply not acked and discarded"; return; }
    wait_log "job=$j finish_acked and freed" 15 worker1 || { fail $T "sbd did not free"; return; }
    alive 9302 && { fail $T "process alive"; return; }
    pass $T
}

# A paused sbd with only running jobs is not noticed: the pid timeout
# covers DISP jobs only. Disconnect for real: sbd dies, its job lives
# on, sbd restarts and recovers the job from its state files.
t_kill9_disconnected()
{
    local T=kill9_disconnected
    local j=$(submit --machines worker1 sleep 9341)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    sbd_crash worker1
    wait_state $j UNKNOWN 15 || { fail $T "no UNKNOWN"; sbd_start worker1; return; }
    as_user bkill -s 9 $j >/dev/null
    [ "$(jstate $j)" = EXIT ] || { fail $T "not EXIT"; sbd_start worker1; return; }
    # the kill never reached sbd: the process lives while sbd is down
    alive 9341 || { fail $T "process gone before sbd is back"; sbd_start worker1; return; }
    sbd_start worker1
    wait_host worker1 ok 60 || { fail $T "worker1 not back"; return; }
    # not in the run list from mbd: sbd kills it at registration
    wait_log "job=$j pid=[0-9]+ not running in mbd, killing it" 15 worker1 ||
        { fail $T "sbd did not kill"; return; }
    sleep 3
    alive 9341 && { fail $T "process alive"; return; }
    wait_log "job=$j finish duplicate" 60 || { fail $T "finish not acked"; return; }
    wait_log "job=$j finish_acked and freed" 15 worker1 || { fail $T "sbd did not free"; return; }
    pass $T
}

t_kill9_all()
{
    local T=kill9_all
    local a=$(submit --machines worker1 sleep 9311)
    local b=$(submit --machines worker2 sleep 9312)
    local c=$(submit --machines $H sleep 9313)
    wait_state $a RUN 15 && wait_state $b RUN 15 || { fail $T "no RUN"; return; }
    as_user bkill -s 9 0 >/dev/null
    for j in $a $b $c; do
        [ "$(jstate $j)" = EXIT ] || { fail $T "job=$j state=$(jstate $j)"; return; }
    done
    sleep 3
    alive 9311 || alive 9312 && { fail $T "process alive"; return; }
    pass $T
}

# orphans: one config mistake, checked from several sides, then healed
t_orphans()
{
    local T
    local run_q=$(submit --queue extra --machines worker1 --tokens lic=1 sleep 25)
    local pend_q=$(submit --queue extra --machines $H sleep 9401)
    local run_h=$(submit --queue normal --machines worker2 sleep 9402)
    local tok=$(submit --queue normal --machines worker1 --tokens lic=1 sleep 9403)
    wait_state $run_q RUN 15 && wait_state $run_h RUN 15 && wait_state $tok RUN 15 ||
        { fail orphans "setup no RUN"; return; }

    # the mistake: queue extra and host worker2 removed
    mbd_stop
    conf_hosts "worker1" 1
    conf_queues "$H worker1" 0
    mbd_start

    T=orphan_marked
    wait_host worker1 ok 30     # the non orphan is UNKNOWN until sbd is back
    [ "$(jstate $run_q)" = ORPHAN ] && [ "$(jstate $pend_q)" = ORPHAN ] &&
    [ "$(jstate $run_h)" = ORPHAN ] && [ "$(jstate $tok)" = RUN ] &&
        pass $T || fail $T "states $(jstate $run_q) $(jstate $pend_q) $(jstate $run_h) $(jstate $tok)"

    T=orphan_frozen
    local r1=$(as_user bkill $run_q 2>&1)
    local r2=$(as_user bmove --to normal $pend_q 2>&1)
    local r3=$(as_user bpriority --priority 1 $pend_q 2>&1)
    [ "$(printf '%s\n%s\n%s\n' "$r1" "$r2" "$r3" | grep -c "not permitted")" = 3 ] &&
        pass $T || fail $T "refusals: $r1 / $r2 / $r3"

    T=orphan_counted
    [ "$(hjobs worker1)" = 2 ] && [ "$(tused)" = 2 ] &&
        pass $T || fail $T "worker1 njobs=$(hjobs worker1) lic used=$(tused)"

    T=orphan_slots_held
    local f1=$(submit --machines worker1 sleep 9411)
    local f2=$(submit --machines worker1 sleep 9412)
    local f3=$(submit --machines worker1 sleep 9413)
    sleep 6
    [ "$(jstate $f1)" = RUN ] && [ "$(jstate $f2)" = RUN ] && [ "$(jstate $f3)" = PEND ] &&
        pass $T || fail $T "fill $(jstate $f1) $(jstate $f2) $(jstate $f3)"

    T=orphan_host_no_register
    wait_log "register from unknown host worker2" 30 &&
        pass $T || fail $T "worker2 sbd not refused"

    T=orphan_finish_frozen
    wait_log "job=$run_q is orphan, finish from sbd=worker1 not acked" 40 &&
        pass $T || fail $T "finish of frozen job not seen"

    # the fix: config restored
    mbd_stop
    conf_full
    mbd_start

    T=orphan_healed
    wait_state $run_q DONE 30 && wait_state $run_h RUN 30 && [ "$(jstate $pend_q)" = PEND ] &&
        pass $T || fail $T "after heal $(jstate $run_q) $(jstate $run_h) $(jstate $pend_q)"

    T=orphan_kill9
    mbd_stop
    conf_hosts "worker1" 1
    conf_queues "$H worker1" 0
    mbd_start
    as_user bkill -s 9 $run_h $pend_q >/dev/null
    [ "$(jstate $run_h)" = EXIT ] && [ "$(jstate $pend_q)" = EXIT ] &&
        pass $T || fail $T "states $(jstate $run_h) $(jstate $pend_q)"

    mbd_stop
    conf_full
    mbd_start
    as_user bkill -s 9 $tok $f1 $f2 $f3 >/dev/null
}

t_token_pool_orphan()
{
    local T=token_pool_orphan
    local j=$(submit --machines worker1 --tokens lic=1 sleep 9501)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    mbd_stop
    conf_hosts "worker1 worker2" 0
    mbd_start
    local s=$(jstate $j)
    local raw=$(as_user bjobs $j 2>&1 | tr '\n' '|')
    mbd_stop
    conf_full
    mbd_start
    [ "$s" = ORPHAN ] && wait_state $j RUN 15 &&
        pass $T || fail $T "orphan=$s healed=$(jstate $j) bjobs=$raw"
    as_user bkill -s 9 $j >/dev/null
}

t_replay_machines_tokens()
{
    local T=replay_machines_tokens
    local j=$(submit --machines $H --tokens lic=1 sleep 9601)
    local d=$(submit --machines worker1 true)
    wait_state $d DONE 20 || { fail $T "no DONE"; return; }
    # threshold 1 period 0: the restart compacts at once
    mbd_stop
    conf_ll 1 0
    mbd_start
    mbd_restart
    local m=$(awk -v j=$j '$1 == "JOB_NEW" && $4 == j' $QA/state/mbd/manifest)
    conf_ll 1000 3600
    mbd_restart
    echo "$m" | grep -q "\"$H\" \"lic=1\"" && [ "$(jstate $j)" = PEND ] &&
        pass $T || fail $T "manifest: $m"
    as_user bkill -s 9 $j >/dev/null
}

t_retention()
{
    local T=retention
    # start from an empty finished list: period 0 drops all at restart
    mbd_stop
    conf_ll 1 0
    mbd_start
    mbd_stop
    conf_ll 2 20
    mbd_start
    local a=$(submit --machines worker1 true)
    local b=$(submit --machines worker1 true)
    wait_state $b DONE 20 || { fail $T "no DONE"; return; }
    sleep 22
    local c=$(submit --machines worker2 true)
    local d=$(submit --machines worker2 true)
    wait_state $d DONE 20 || { fail $T "no DONE"; return; }
    # a restart checks the threshold at once: a b expired, c d young
    mbd_restart
    local done=$(as_user bjobs --done 2>/dev/null | awk 'NR > 1 {print $1}' | sort -n | tr '\n' ' ')
    mlog | grep -q "dropped=2 kept=2" &&
    [ "$done" = "$c $d " ] &&
        pass $T || fail $T "done list: $done"
    mbd_stop
    conf_ll 1000 3600
    mbd_start
}

t_suspend_restart()
{
    local T=suspend_restart
    # threshold 1 period 0: every restart compacts
    mbd_stop
    conf_ll 1 0
    mbd_start
    wait_host worker1 ok 20 && wait_host worker2 ok 20
    submit true >/dev/null   # something finished to compact away
    # j on one host, k on both: stop and cont must move the counters of
    # every host of k, not only its first one
    local j=$(submit -m worker1 sleep 8)
    local k=$(submit --nhosts 2 sleep 9)
    wait_state $j RUN 20 && wait_state $k RUN 20 ||
        { fail $T "no RUN"; return; }
    as_user bkill -s stop $j >/dev/null
    as_user bkill -s stop $k >/dev/null
    wait_state $j SUSP 10 && wait_state $k SUSP 10 ||
        { fail $T "no SUSP: $(jstate $j) $(jstate $k)"; return; }
    mbd_restart
    wait_host worker1 ok 20
    mbd_restart
    wait_host worker1 ok 20
    [ "$(jstate $j) $(jstate $k)" = "SUSP SUSP" ] ||
        { fail $T "after restart: $(jstate $j) $(jstate $k)"; return; }
    # frozen: past their 8 and 9 seconds they are still there
    sleep 11
    alive 8 && alive 9 || { fail $T "ran while suspended"; return; }
    as_user bkill -s cont $j >/dev/null
    as_user bkill -s cont $k >/dev/null
    wait_state $j DONE 30 && wait_state $k DONE 30 ||
        { fail $T "no DONE: $(jstate $j) $(jstate $k)"; return; }
    local ev="$( (as_user bhist $j; as_user bhist $k) | grep -oE 'Suspended|Resumed' | tr '\n' ' ')"
    [ "$ev" = "Suspended Resumed Suspended Resumed " ] &&
        pass $T || fail $T "bhist events: $ev"
    mbd_stop
    conf_ll 1000 3600
    mbd_start
}

t_gpu_multihost()
{
    local T=gpu_multihost
    # a job on both sims with one gpu each must hold a gpu on both, not
    # only on the first one: mbd_assert_counters() checks the gpu ids.
    # The jobs write their environment: CUDA_VISIBLE_DEVICES is set on
    # a job of one host only
    mkdir -p $QA/env; chmod 777 $QA/env
    printf '#!/bin/sh\nenv > %s/env/$1\nsleep $2\n' $QA > $QA/env.sh
    chmod 755 $QA/env.sh
    local a=$(submit -m worker1 --gpus 1 $QA/env.sh a 8)
    local b=$(submit -m worker2 --gpus 1 $QA/env.sh b 8)
    wait_state $a RUN 20 && wait_state $b RUN 20 ||
        { fail $T "no RUN"; return; }
    local k=$(submit --nhosts 2 --gpus 1 $QA/env.sh k 3)
    wait_state $k RUN 20 || { fail $T "k no RUN: $(jstate $k)"; return; }
    wait_state $k DONE 20 || { fail $T "k no DONE: $(jstate $k)"; return; }
    wait_state $a DONE 20 && wait_state $b DONE 20 ||
        { fail $T "no DONE"; return; }
    grep -q '^CUDA_VISIBLE_DEVICES=' $QA/env/a &&
    ! grep -q '^CUDA_VISIBLE_DEVICES=' $QA/env/k ||
        { fail $T "CUDA_VISIBLE_DEVICES, see $QA/env"; return; }
    kill -0 "$(cat $QA/mbd.pid)" 2>/dev/null &&
    ! mlog | grep -q "bad counters" &&
        pass $T || fail $T "mbd died or bad counters, see $QA"
}

t_manifest_removed()
{
    local T=manifest_removed
    # the jobs in memory are no longer on disk: mbd must die at its
    # next write, not quietly start a new manifest
    rm -f $QA/state/mbd/manifest
    local j=$(submit true)
    sleep 2
    local dead=0
    kill -0 "$(cat $QA/mbd.pid)" 2>/dev/null || dead=1
    mbd_start
    wait_host worker1 ok 20
    [ -z "$j" ] && [ $dead = 1 ] && mlog | grep -q "integrity lost" &&
        pass $T || fail $T "job=$j dead=$dead, see $QA"
}

t_finish_reused_id()
{
    local T=finish_reused_id
    # a job runs on worker1 while the mbd state is removed: the new mbd
    # gives its id to a held job, the finish sbd sends later is not for
    # it and must not crash mbd
    local j=$(submit -m worker1 sleep 8)
    wait_state $j RUN 20 || { fail $T "no RUN"; return; }
    mbd_stop
    rm -rf $QA/state/mbd
    mbd_start
    wait_host worker1 ok 20
    # held array from 1: its last element gets the id of the running job
    local a=$(submit -H --array 1-$j true)
    [ "$a" = 1 ] || { fail $T "array id $a, ids not restarted"; return; }
    sleep 12
    local c1=$(mlog | grep -c "is held, finish from sbd=worker1 ignored")
    # acked: sbd does not send it again
    sleep 20
    local c2=$(mlog | grep -c "is held, finish from sbd=worker1 ignored")
    kill -0 "$(cat $QA/mbd.pid)" 2>/dev/null &&
    [ "$(jstate $j)" = HELD ] &&
    [ "$c1" -ge 1 ] && [ "$c1" = "$c2" ] &&
        pass $T || fail $T "mbd died or finish not acked $c1 $c2, see $QA"
    as_user bkill $a >/dev/null 2>&1
}

# USER_MAX_CPUS = 4 on normal: a user holds at most 4 CPUs there,
# a job of more than 4 is refused, the count survives an mbd restart
undo_limit()
{
    as_user bkill -s 9 0 >/dev/null 2>&1
    mbd_stop
    conf_full
    mbd_start
}

t_user_max_cpus()
{
    local T=user_max_cpus
    mbd_stop
    conf_queues "$H worker1 worker2" 1 4
    mbd_start
    wait_host worker1 ok 20 && wait_host worker2 ok 20
    local a=$(submit -m worker1 -n 2 sleep 9701)
    local b=$(submit -m worker2 -n 2 sleep 9702)
    wait_state $a RUN 15 && wait_state $b RUN 15 ||
        { fail $T "no RUN $(jstate $a) $(jstate $b)"; undo_limit; return; }
    # 4 held: worker1 has 2 free CPUs, the limit keeps c pending
    local c=$(submit -m worker1 -n 1 sleep 9703)
    sleep 5
    local reason=$(as_user bjobs -p 2>/dev/null | grep -c "user CPU limit")
    [ "$(jstate $c)" = PEND ] && [ "$reason" -ge 1 ] ||
        { fail $T "c=$(jstate $c) reason=$reason"; undo_limit; return; }
    # larger than the limit on its own: refused at submit
    local big=$(submit -m worker1 -n 8 sleep 9704)
    [ -z "$big" ] ||
        { fail $T "job of 8 cpus accepted id=$big"; undo_limit; return; }
    # the counts are rebuilt from the running jobs after a restart
    mbd_restart
    wait_host worker1 ok 20
    sleep 5
    [ "$(jstate $c)" = PEND ] ||
        { fail $T "after restart c=$(jstate $c)"; undo_limit; return; }
    as_user bkill -s 9 $a >/dev/null
    wait_state $c RUN 15 ||
        { fail $T "c not RUN after a freed, $(jstate $c)"; undo_limit; return; }
    as_user bkill -s 9 $b $c >/dev/null
    mbd_stop
    conf_full
    mbd_start
    pass $T
}

# ---------------------------------------------------------------- job lifetime
#
# A job lives until the last process in its cgroup exits, sbd never
# kills on its own. The job scripts are in $QA/jobs, see jobs_write.
# Without a working cgroup sbd runs in process group mode and the
# setsid processes escape: the tests that need the cgroup skip.

jobs_write()
{
    mkdir -p $QA/jobs
    cat > $QA/jobs/linger.sh <<'END'
#!/bin/sh
sleep 9 &
exit 3
END
    cat > $QA/jobs/linger_long.sh <<'END'
#!/bin/sh
sleep 20 &
exit 3
END
    cat > $QA/jobs/escape.sh <<'END'
#!/bin/sh
setsid sleep 9501 &
exit 0
END
    cat > $QA/jobs/escape_kill.sh <<'END'
#!/bin/sh
setsid sleep 9502 &
exit 0
END
    cat > $QA/jobs/nousr2.sh <<'END'
#!/bin/sh
setsid sh -c 'trap "" USR2; sleep 9503' &
exit 0
END
    chmod 755 $QA/jobs $QA/jobs/*.sh
}

cgroup_ok()
{
    ! slog worker1 | grep -q "cgroup init failed"
}

xstatus()   # job, the exit_status of its finish in bhist
{
    as_user bhist $1 2>/dev/null | grep -oP 'exit_status: \K[0-9]+' | tail -1
}

t_linger()
{
    local T=linger
    local j=$(submit --machines worker1 $QA/jobs/linger.sh)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    # the script exited at once, its sleep 9 keeps the job
    sleep 4
    [ "$(jstate $j)" = RUN ] || { fail $T "not RUN after script exit, state=$(jstate $j)"; return; }
    wait_state $j EXIT 20 || { fail $T "no EXIT, state=$(jstate $j)"; return; }
    [ "$(xstatus $j)" = 768 ] && pass $T || fail $T "exit_status=$(xstatus $j), not 768"
}

t_setsid_signals()
{
    local T=setsid_signals
    cgroup_ok || { skip $T "no cgroup"; return; }
    local j=$(submit --machines worker1 $QA/jobs/escape.sh)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    sleep 3
    [ "$(jstate $j)" = RUN ] || { fail $T "not RUN after script exit, state=$(jstate $j)"; return; }
    alive 9501 || { fail $T "no setsid sleep"; return; }

    as_user bkill -s stop $j >/dev/null
    wait_state $j SUSP 10 || { fail $T "no SUSP, state=$(jstate $j)"; return; }
    grep -q "frozen 1" $CG/worker1/job_$j/cgroup.events || { fail $T "cgroup not frozen"; return; }
    as_user bkill -s cont $j >/dev/null
    wait_state $j RUN 10 || { fail $T "no RUN after cont, state=$(jstate $j)"; return; }
    grep -q "frozen 0" $CG/worker1/job_$j/cgroup.events || { fail $T "cgroup still frozen"; return; }

    # term reaches the setsid sleep, the script was reaped with 0: the
    # signal becomes the exit status
    as_user bkill -s term $j >/dev/null
    wait_state $j EXIT 15 || { fail $T "no EXIT after term, state=$(jstate $j)"; return; }
    alive 9501 && { fail $T "setsid sleep alive"; return; }
    [ "$(xstatus $j)" = 15 ] && pass $T || fail $T "exit_status=$(xstatus $j), not 15"
}

t_setsid_kill9()
{
    local T=setsid_kill9
    cgroup_ok || { skip $T "no cgroup"; return; }
    local j=$(submit --machines worker1 $QA/jobs/escape_kill.sh)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    sleep 3
    alive 9502 || { fail $T "no setsid sleep"; return; }
    as_user bkill -s 9 $j >/dev/null
    [ "$(jstate $j)" = EXIT ] || { fail $T "not EXIT at once, state=$(jstate $j)"; return; }
    wait_log "job=$j finish_acked and freed" 15 worker1 || { fail $T "sbd did not free"; return; }
    alive 9502 && { fail $T "setsid sleep alive"; return; }
    [ -d $CG/worker1/job_$j ] && fail $T "cgroup job_$j left" || pass $T
}

t_linger_sbd_restart()
{
    local T=linger_sbd_restart
    local j=$(submit --machines worker1 $QA/jobs/linger_long.sh)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    # script reaped, its exit status persisted, the sleep 20 keeps the job
    wait_log "job=$j reaped" 10 worker1 || { fail $T "script not reaped"; return; }
    sbd_stop worker1
    sleep 2
    sbd_start worker1
    wait_host worker1 ok 30 || { fail $T "worker1 not back"; return; }
    wait_state $j RUN 15 || { fail $T "not RUN after restart, state=$(jstate $j)"; return; }
    wait_state $j EXIT 40 || { fail $T "no EXIT, state=$(jstate $j)"; return; }
    slog worker1 | grep -q "job=$j read exit file" && { fail $T "status from exit file, not state"; return; }
    [ "$(xstatus $j)" = 768 ] && pass $T || fail $T "exit_status=$(xstatus $j), not 768"
}

t_no_children()
{
    local T=no_children
    local j=$(submit --machines worker1 true)
    local k=$(submit --machines worker1 false)
    wait_state $j DONE 15 && wait_state $k EXIT 15 &&
        pass $T || fail $T "states: $(jstate $j) $(jstate $k)"
}

# --terminate after the script exited: SIGUSR2 at the deadline, the
# setsid process ignores it, SIGKILL after the 60 seconds grace. The
# deadline has minute granularity: up to 3 minutes.
t_terminate_setsid()
{
    local T=terminate_setsid
    cgroup_ok || { skip $T "no cgroup"; return; }
    local dl=$(date -d '+2 min' +%H:%M)
    local j=$(submit --machines worker1 --terminate $dl $QA/jobs/nousr2.sh)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    sleep 3
    alive 9503 || { fail $T "no setsid sleep"; return; }
    wait_log "job=$j terminate_time reached" 130 worker1 || { fail $T "no SIGUSR2"; return; }
    sleep 3
    alive 9503 || { fail $T "sleep did not ignore SIGUSR2"; return; }
    wait_log "job=$j grace expired" 70 worker1 || { fail $T "no SIGKILL"; return; }
    wait_log "job=$j finish_acked and freed" 15 worker1 || { fail $T "sbd did not free"; return; }
    alive 9503 && fail $T "setsid sleep alive" || pass $T
}

# cpu pinning: cpuset.cpus of a job holds its own cpus of the host,
# sbd takes them back at restart from the job cgroups. worker1 has
# NCPU 4: on a box with fewer than 4 cpus the second job finds no free
# cpus and runs unpinned.
cpus_count()   # cpu list, "0-1,4", prints the number of cpus
{
    echo "$1" | tr ',' '\n' | awk -F- 'NF == 2 {n += $2 - $1 + 1; next}
                                     NF == 1 && $1 != "" {n++} END {print n + 0}'
}

cpus_overlap()   # two cpu lists, true when they share a cpu
{
    local a b
    a=$(echo "$1" | tr ',' '\n' | awk -F- '{e = (NF == 2) ? $2 : $1; for (c = $1; c <= e; c++) print c}')
    b=$(echo "$2" | tr ',' '\n' | awk -F- '{e = (NF == 2) ? $2 : $1; for (c = $1; c <= e; c++) print c}')
    [ -n "$(comm -12 <(echo "$a" | sort) <(echo "$b" | sort))" ]
}

t_cpuset()
{
    local T=cpuset
    cgroup_ok || { skip $T "no cgroup"; return; }
    if slog worker1 | grep -q "cgroup no cpuset"; then
        skip $T "no cpuset controller"
        return
    fi
    local ncpu=$(slog worker1 | grep -oP "cgroup cpuset cpus=\K[0-9]+" | tail -1)
    [ -n "$ncpu" ] || { fail $T "no cgroup cpuset cpus in the worker1 log"; return; }

    local j=$(submit --machines worker1 --cpus 2 sleep 9611)
    wait_state $j RUN 15 || { fail $T "no RUN"; return; }
    local k=$(submit --machines worker1 --cpus 2 sleep 9612)
    wait_state $k RUN 15 || { fail $T "second job no RUN"; return; }
    local cj=$(cat $CG/worker1/job_$j/cpuset.cpus)
    local ck=$(cat $CG/worker1/job_$k/cpuset.cpus)

    if [ $ncpu -lt 4 ]; then
        # oversubscribed: what does not fit runs unpinned
        slog worker1 | grep -q "job=$k not pinned" || { fail $T "job $k: no not pinned log"; return; }
        [ -z "$ck" ] && pass $T || fail $T "job $k pinned to $ck on $ncpu cpus"
        return
    fi

    [ "$(cpus_count "$cj")" = 2 ] || { fail $T "job $j cpuset.cpus=$cj, not 2 cpus"; return; }
    [ "$(cpus_count "$ck")" = 2 ] || { fail $T "job $k cpuset.cpus=$ck, not 2 cpus"; return; }
    cpus_overlap "$cj" "$ck" && { fail $T "jobs share cpus: $cj and $ck"; return; }

    # sbd restart: the cpus come back from the cgroups, a new job gets
    # the cpus of the one that ended, not those of the one running
    sbd_stop worker1
    sleep 2
    sbd_start worker1
    wait_host worker1 ok 30 || { fail $T "worker1 not back"; return; }
    wait_log "job=$k cpuset restored cpus=2" 10 worker1 || { fail $T "job $k cpus not restored"; return; }
    as_user bkill -s 9 $j >/dev/null
    wait_state $j EXIT 15 || { fail $T "job $j no EXIT"; return; }
    local l=$(submit --machines worker1 --cpus 2 sleep 9613)
    wait_state $l RUN 15 || { fail $T "third job no RUN"; return; }
    local cl=$(cat $CG/worker1/job_$l/cpuset.cpus)
    cpus_overlap "$cl" "$ck" && { fail $T "after restart $cl shares cpus with $ck"; return; }
    [ "$(cpus_count "$cl")" = 2 ] && pass $T || fail $T "job $l cpuset.cpus=$cl, not 2 cpus"
}

t_counters()
{
    local T=counters_and_alive
    kill -0 "$(cat $QA/mbd.pid)" 2>/dev/null &&
    ! mlog | grep -q "bad counters" &&
    ! grep -q "Assertion" $QA/mbd.out &&
        pass $T || fail $T "mbd died or counters off, see $QA"
}

# bsub --every-host: the job script runs on both sims, each copy
# writes its environment to $QA/every/<jobid>.<rank>
every_write()
{
    mkdir -p $QA/every; chmod 777 $QA/every
    # $1 rank that exits 3 after 2 seconds, none: no rank; $2 seconds the
    # others sleep, with a 96xx tag to find them; $3 rank that exits 0
    # at once, optional
    cat > $QA/every.sh <<END
#!/bin/sh
env > $QA/every/\$LL_JOBID.\$LL_HOST_RANK
if [ "\$LL_HOST_RANK" = "\$3" ]; then
    exit 0
fi
if [ "\$LL_HOST_RANK" = "\$1" ]; then
    sleep 2
    exit 3
fi
sleep \$2
END
    chmod 755 $QA/every.sh
}

t_every_host_done()
{
    local T=every_host_done
    every_write
    local j=$(submit -m worker1,worker2 --every-host --gpus 1 \
        $QA/every.sh none 3)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    wait_state $j DONE 20 || { fail $T "no DONE: $(jstate $j)"; return; }
    local e0=$QA/every/$j.0 e1=$QA/every/$j.1
    [ -f $e0 ] && [ -f $e1 ] || { fail $T "no env from both hosts"; return; }
    grep -q '^LL_NHOSTS=2$' $e0 && grep -q '^LL_NHOSTS=2$' $e1 &&
    grep -q '^LL_HOST_RANK=0$' $e0 && grep -q '^LL_HOST_RANK=1$' $e1 ||
        { fail $T "rank or nhosts, see $QA/every"; return; }
    local h0=$(grep '^LL_HEAD_HOST=' $e0) h1=$(grep '^LL_HEAD_HOST=' $e1)
    [ -n "$h0" ] && [ "$h0" = "$h1" ] ||
        { fail $T "head host $h0 $h1"; return; }
    grep -q '^CUDA_VISIBLE_DEVICES=' $e0 &&
    grep -q '^CUDA_VISIBLE_DEVICES=' $e1 ||
        { fail $T "CUDA_VISIBLE_DEVICES, see $QA/every"; return; }
    mlog | grep -q "job=$j running on all 2 hosts" &&
    mlog | grep -q "job=$j all 2 hosts done failed=0" ||
        { fail $T "mbd log, see $QA"; return; }
    pass $T
}

# stdout and stderr per host: %R is the rank in --stdout, and without
# --stdout a job on every host writes stdout.<jobid>.<rank>, one file
# per copy, a job on one host stdout.<jobid> as before
t_every_host_stdio()
{
    local T=every_host_stdio
    mkdir -p $QA/every; chmod 777 $QA/every
    cat > $QA/every_echo.sh <<END
#!/bin/sh
echo "out rank=\$LL_HOST_RANK"
echo "err rank=\$LL_HOST_RANK" >&2
END
    chmod 755 $QA/every_echo.sh

    local j=$(as_user bsub -o $QA/every/out.%J.%R -e $QA/every/err.%J.%R \
        -m worker1,worker2 --every-host $QA/every_echo.sh 2>&1 | grep -oP 'Job <\K[0-9]+')
    wait_state $j DONE 20 || { fail $T "no DONE: $(jstate $j)"; return; }
    for r in 0 1; do
        grep -q "^out rank=$r\$" $QA/every/out.$j.$r &&
        grep -q "^err rank=$r\$" $QA/every/err.$j.$r ||
            { fail $T "%R: no out/err.$j.$r, see $QA/every"; return; }
    done

    local k=$(as_user "cd $QA/every; bsub -m worker1,worker2 --every-host $QA/every_echo.sh" \
        2>&1 | grep -oP 'Job <\K[0-9]+')
    wait_state $k DONE 20 || { fail $T "default: no DONE: $(jstate $k)"; return; }
    for r in 0 1; do
        grep -q "^out rank=$r\$" $QA/every/stdout.$k.$r &&
        grep -q "^err rank=$r\$" $QA/every/stderr.$k.$r ||
            { fail $T "default: no stdout/stderr.$k.$r, see $QA/every"; return; }
    done

    local l=$(as_user "cd $QA/every; bsub -m worker1 $QA/every_echo.sh" \
        2>&1 | grep -oP 'Job <\K[0-9]+')
    wait_state $l DONE 20 || { fail $T "one host: no DONE: $(jstate $l)"; return; }
    grep -q "^out rank=0\$" $QA/every/stdout.$l ||
        { fail $T "one host: no stdout.$l, see $QA/every"; return; }
    pass $T
}

t_every_host_fail()
{
    local T=every_host_fail
    every_write
    # rank 1 exits 3 after 2 seconds, rank 0 sleeps 10: mbd kills
    # nothing, the job runs until rank 0 is done, then EXIT with the
    # exit status of rank 1
    local j=$(submit -m worker1,worker2 --every-host $QA/every.sh 1 10)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    wait_log "job=$j rank=1 host=worker2 finished state=1" 10 ||
        { fail $T "rank 1 did not fail, see $QA"; return; }
    sleep 2
    [ "$(jstate $j)" = RUN ] || { fail $T "not RUN after rank 1 failed: $(jstate $j)"; return; }
    wait_state $j EXIT 20 || { fail $T "no EXIT: $(jstate $j)"; return; }
    mlog | grep -q "job=$j ending=" && { fail $T "mbd ended the job, see $QA"; return; }
    [ "$(xstatus $j)" = 768 ] && pass $T || fail $T "exit_status=$(xstatus $j), not 768"
}

t_every_host_bkill()
{
    local T=every_host_bkill
    every_write
    local j=$(submit -m worker1,worker2 --every-host $QA/every.sh none 9602)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    as_user bkill $j >/dev/null
    wait_state $j EXIT 20 || { fail $T "no EXIT: $(jstate $j)"; return; }
    alive 9602 && { fail $T "process alive"; return; }
    mlog | grep -q "job=$j sig=15 sent to 2 hosts" ||
        { fail $T "signal not on both hosts, see $QA"; return; }
    pass $T
}

t_every_host_reject()
{
    local T=every_host_reject
    every_write
    # worker2 rejects, the copy on worker1 is killed, the job goes back
    # to pending, worker2 tainted
    local jd=$QA/state/sbd/worker2/jobs
    mv $jd $jd.save && touch $jd
    local j=$(submit -m worker1,worker2 --every-host $QA/every.sh none 9603)
    wait_log "job=$j rank=[01] rejected by sbd=worker2" 15 ||
        { fail $T "no reject"; rm -f $jd; mv $jd.save $jd; return; }
    wait_log "job=$j all 2 hosts done, back to pending" 15 ||
        { fail $T "not back to pending"; rm -f $jd; mv $jd.save $jd; return; }
    rm -f $jd; mv $jd.save $jd
    [ "$(jstate $j)" = PEND ] || { fail $T "state=$(jstate $j)"; return; }
    sleep 2
    alive 9603 && { fail $T "copy on worker1 alive"; return; }
    as_user bkill -s 9 $j >/dev/null
    pass $T
}

# an mbd restart keeps the ranks: rank 1 finished before it, the job
# still ends DONE, not back to pending as a lost host. bhist names the
# ranks
t_every_host_mbd_restart()
{
    local T=every_host_mbd_restart
    every_write
    local j=$(submit -m worker1,worker2 --every-host $QA/every.sh none 9604 1)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    wait_log "job=$j rank=1 host=worker2 finished" 15 ||
        { fail $T "rank 1 did not finish"; return; }
    mbd_stop
    mbd_start
    wait_host worker1 ok 20 && wait_host worker2 ok 20 ||
        { fail $T "hosts not back"; return; }
    [ "$(jstate $j)" = RUN ] || { fail $T "not RUN after restart: $(jstate $j)"; return; }
    pkill -u "$U" -f "sleep 9604\$"
    wait_state $j EXIT 20 || { fail $T "no EXIT: $(jstate $j)"; return; }
    mlog | grep -q "job=$j all 2 hosts done, back to pending" &&
        { fail $T "requeued as lost"; return; }
    local h=$(as_user bhist -l $j)
    echo "$h" | grep -q "Forked  rank 0 on worker1" &&
    echo "$h" | grep -q "Forked  rank 1 on worker2" &&
    echo "$h" | grep -q "Host done  rank 1 on worker2 done" ||
        { fail $T "bhist ranks: $h"; return; }
    pass $T
}

# an sbd down during a job on every host: the job is UNKNOWN, back to
# RUN when the sbd is back, then DONE
t_every_host_sbd_down()
{
    local T=every_host_sbd_down
    every_write
    local j=$(submit -m worker1,worker2 --every-host $QA/every.sh none 8)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    sbd_stop worker2
    wait_state $j UNKNOWN 15 || { fail $T "no UNKNOWN: $(jstate $j)"; return; }
    sbd_start worker2
    wait_host worker2 ok 20 || { fail $T "worker2 not back"; return; }
    wait_state $j DONE 30 || { fail $T "no DONE: $(jstate $j)"; return; }
    pass $T
}

# an sbd down, then bkill -s 9: EXIT at once, the copy on worker1
# killed, the copy on worker2 killed when its sbd registers again
t_every_host_sbd_down_kill9()
{
    local T=every_host_sbd_down_kill9
    every_write
    local j=$(submit -m worker1,worker2 --every-host $QA/every.sh none 9605)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    sbd_stop worker2
    wait_state $j UNKNOWN 15 || { fail $T "no UNKNOWN: $(jstate $j)"; return; }
    as_user bkill -s 9 $j >/dev/null
    [ "$(jstate $j)" = EXIT ] || { fail $T "not EXIT at once: $(jstate $j)"; return; }
    sleep 3
    [ "$(pgrep -u "$U" -f "sleep 9605\$" | wc -l)" = 1 ] ||
        { fail $T "not one copy left while worker2 is down"; return; }
    sbd_start worker2
    wait_host worker2 ok 20 || { fail $T "worker2 not back"; return; }
    sleep 5
    alive 9605 && { fail $T "copy on worker2 alive"; return; }
    pass $T
}

# rank 1 lost while the sbd of rank 0 is down: mbd cannot reach rank
# 0, its SIGTERM goes with the run list when worker1 registers, the
# job goes back to pending
t_every_host_term_register()
{
    local T=every_host_term_register
    mkdir -p $QA/every; chmod 777 $QA/every
    cat > $QA/every_pid.sh <<END
#!/bin/sh
echo \$\$ > $QA/every/\$LL_JOBID.pid.\$LL_HOST_RANK
exec sleep 9607
END
    chmod 755 $QA/every_pid.sh
    local j=$(submit -m worker1,worker2 --every-host $QA/every_pid.sh)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    local p0=$(cat $QA/every/$j.pid.0)
    local p1=$(cat $QA/every/$j.pid.1)
    local sd=$QA/state/sbd/worker2/state
    sbd_stop worker1
    sbd_stop worker2
    sleep 2
    # worker2 lost the job: no record, its copy gone
    kill $p1
    mv $sd $sd.save
    mkdir $sd
    sbd_start worker2
    wait_log "job=$j rank=1 reported missing by sbd=worker2" 20
    local missing=$?
    mlog | grep -q "job=$j rank=0 host=worker1 disconnected, TERM at register"
    local deferred=$?
    kill -0 $p0
    local alive0=$?
    sbd_start worker1
    wait_host worker1 ok 20
    rm -rf $sd.save
    [ $missing = 0 ] || { fail $T "no missing"; return; }
    [ $deferred = 0 ] || { fail $T "no TERM deferred for worker1"; return; }
    [ $alive0 = 0 ] || { fail $T "copy on worker1 gone before its sbd is back"; return; }
    wait_log "job=$j sig=15 at register" 20 worker1 ||
        { fail $T "no TERM at register on worker1"; return; }
    wait_log "job=$j all 2 hosts done, back to pending" 20 ||
        { fail $T "not back to pending"; return; }
    kill -0 $p0 2>/dev/null && { fail $T "copy on worker1 alive"; return; }
    as_user bkill -s 9 $j >/dev/null
    pass $T
}

# a plain bkill on a job on every host whose ranks trap TERM: rank 0
# ends after 1 second, rank 1 after 4. mbd does not kill rank 1 when
# rank 0 exits: both handlers finish, no ending
t_every_host_bkill_trap()
{
    local T=every_host_bkill_trap
    mkdir -p $QA/every; chmod 777 $QA/every
    cat > $QA/every_trap.sh <<END
#!/bin/sh
trap 'sleep \$((1 + LL_HOST_RANK * 3)); touch $QA/every/\$LL_JOBID.trap.\$LL_HOST_RANK; exit 3' TERM
sleep 9606 &
wait
END
    chmod 755 $QA/every_trap.sh
    local j=$(submit -m worker1,worker2 --every-host $QA/every_trap.sh)
    wait_state $j RUN 20 || { fail $T "no RUN: $(jstate $j)"; return; }
    sleep 1
    as_user bkill $j >/dev/null
    wait_state $j EXIT 20 || { fail $T "no EXIT: $(jstate $j)"; return; }
    [ -f $QA/every/$j.trap.0 ] && [ -f $QA/every/$j.trap.1 ] ||
        { fail $T "a TERM handler did not finish, see $QA/every"; return; }
    mlog | grep -q "job=$j ending=" &&
        { fail $T "mbd ended the job, see $QA"; return; }
    pkill -u "$U" -f "sleep 9606\$"
    pass $T
}

# --machines keeps the order: worker2 first is rank 0 and the head,
# LL_NCPUS the cpus per host. A host listed twice is refused
t_machines_order()
{
    local T=machines_order
    every_write
    local j=$(submit -m worker2,worker1 --every-host --cpus 2 \
        $QA/every.sh none 2)
    wait_state $j DONE 20 || { fail $T "no DONE: $(jstate $j)"; return; }
    local e0=$QA/every/$j.0 e1=$QA/every/$j.1
    grep -q '^LL_HEAD_HOST=worker2$' $e0 &&
    grep -q '^LL_HEAD_HOST=worker2$' $e1 ||
        { fail $T "head not worker2, see $QA/every"; return; }
    grep -q '^LL_HOSTS=worker2:2,worker1:2$' $e0 ||
        { fail $T "LL_HOSTS order, see $QA/every"; return; }
    grep -q '^LL_NCPUS=2$' $e0 && grep -q '^LL_NCPUS=2$' $e1 ||
        { fail $T "LL_NCPUS, see $QA/every"; return; }
    as_user bsub -o /dev/null -m worker1,worker1 true >/dev/null 2>&1 &&
        { fail $T "host twice accepted"; return; }
    pass $T
}

# The system tests of src/tests/system against this sim cluster, as a
# regression run. Not in the default list: SIMQA_ONLY=t_system.
t_system()
{
    local sys=$(cd "$(dirname "$0")/../system" && pwd)
    as_user "LL_TEST_HOST=worker1 bash $sys/run_tests.sh" > $QA/system.out 2>&1
    grep -E "^(PASS|FAIL|SKIP)" $QA/system.out | sed 's/^/  system /'
    grep -q "^FAIL" $QA/system.out &&
        fail system "see $QA/system.out" || pass system
}

# one test's leftovers never leak into the next: kill every job, wait
# for both workers ok, a taint expires within 60 seconds
settle()
{
    as_user bkill -s 9 0 >/dev/null 2>&1
    wait_host worker1 ok 75
    wait_host worker2 ok 75
}

# ---------------------------------------------------------------- main

[ "$(id -u)" = 0 ] || { echo "simqa: run as root"; exit 1; }
id "$U" >/dev/null 2>&1 || { echo "simqa: no user $U"; exit 1; }
chmod 755 $QA
jobs_write
[ -d $CG ] && echo "simqa: removing $CG of a previous run"
cg_clean

conf_ll 1000 3600
conf_full
mbd_start
sbd_start worker1
sbd_start worker2
wait_host worker1 ok 20 && wait_host worker2 ok 20 ||
    { echo "simqa: cluster did not come up, see $QA"; SIMQA_KEEP=1; exit 1; }

for t in ${SIMQA_ONLY:-t_kill9_running t_kill9_disp t_kill9_all \
         t_pid_timeout t_pid_timeout_mbd_restart t_kill9_disconnected \
         t_taint t_orphans t_token_pool_orphan t_replay_machines_tokens \
         t_retention t_suspend_restart t_gpu_multihost t_manifest_removed \
         t_finish_reused_id t_user_max_cpus t_linger t_setsid_signals \
         t_setsid_kill9 t_linger_sbd_restart t_no_children \
         t_terminate_setsid t_every_host_done t_every_host_stdio t_every_host_fail \
         t_every_host_bkill t_every_host_reject t_machines_order \
         t_every_host_mbd_restart t_every_host_sbd_down \
         t_every_host_sbd_down_kill9 t_every_host_term_register \
         t_every_host_bkill_trap t_cpuset \
         t_counters}; do
    settle
    echo "START: ${t#t_} $(date +%T)"
    $t
done

echo ""
echo "Results: $PASS passed, $FAIL failed"
echo "Elapsed: $((SECONDS / 60))m $((SECONDS % 60))s"
[ $FAIL -eq 0 ] || SIMQA_KEEP=1
[ $FAIL -eq 0 ]
