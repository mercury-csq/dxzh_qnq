#!/bin/sh

VERSION=2026-08-12-busybox-v5
APP_DIR=/opt/sample/svp
LOG_DIR=$APP_DIR/log
APP=$APP_DIR/dxzh_qnq
MODEL=$APP_DIR/data/model/yolov8.om
RECEIVED=$APP_DIR/received_files
UPDATE_DIR=$APP_DIR/.update
APP_PID_FILE=/var/run/dxzh_qnq.pid
READY_FILE=/var/run/onvif_supervisor.ready
STATE_FILE=/var/run/dxzh_qnq.state
LOCK_DIR=/var/run/onvif_supervisor.lock
CONTROL_DIR=/tmp/onvif_control
APP_LOG=$LOG_DIR/onvif.log
WATCHDOG_LOG=$LOG_DIR/onvif_watchdog.log
FAILED_UPDATE_LOG=$LOG_DIR/onvif_update_failed.log
FAILURE_FILE=/var/run/onvif_update.failure
UPDATE_ATTEMPTS=3
DESIRED_STATE=running
RESTARTING=no
RESTART_FAILURES=0
MAX_RESTART_FAILURES=3
APP_STARTED_AT=0

export LD_LIBRARY_PATH=$APP_DIR/lib:/usr/local/ffmpeg/lib:/usr/local/lib:/usr/lib:/opt/lib
export PATH=/usr/local/ffmpeg/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

if [ "${1:-run}" = version ]; then
    echo "$VERSION"
    exit 0
fi

log()
{
    now=`date '+%Y-%m-%d %H:%M:%S'`
    echo "$now [supervisor] $*" >> "$WATCHDOG_LOG"
    trim_log "$WATCHDOG_LOG" 50
}

trim_log()
{
    file=$1
    max_lines=$2
    [ -f "$file" ] || return 0
    lines=`wc -l < "$file" 2>/dev/null`
    case "$lines" in
        ''|*[!0-9]*) return 0 ;;
    esac
    if [ "$lines" -gt "$max_lines" ]; then
        tail -n "$max_lines" "$file" > "$file.tmp.$$" && mv -f "$file.tmp.$$" "$file"
    fi
}

write_app_log()
{
    # Keep the active log bounded without replacing the file while a process has it open.
    line_count=0
    while IFS= read -r line || [ -n "$line" ]; do
        printf '%s\n' "$line" >> "$APP_LOG"
        line_count=`expr "$line_count" + 1`
        if [ "$line_count" -ge 1000 ]; then
            tail -n 900 "$APP_LOG" > "$APP_LOG.tmp.$$" && cat "$APP_LOG.tmp.$$" > "$APP_LOG"
            rm -f "$APP_LOG.tmp.$$"
            line_count=900
        fi
    done
}

set_state()
{
    value=$1
    tmp="$STATE_FILE.tmp.$$"
    echo "$value" > "$tmp"
    if [ "$?" -ne 0 ]; then
        return 1
    fi
    mv -f "$tmp" "$STATE_FILE"
    return $?
}

app_pids()
{
    for proc in /proc/[0-9]*
    do
        [ -d "$proc" ] || continue
        exe=`readlink "$proc/exe" 2>/dev/null`
        case "$exe" in
            "$APP"|"$APP "*) basename "$proc" ;;
        esac
    done
}

first_app_pid()
{
    app_pids | sed -n '1p'
}

start_app()
{
    pid=`first_app_pid`
    if [ -n "$pid" ]; then
        echo "$pid" > "$APP_PID_FILE"
        if [ "$RESTARTING" = no ]; then
            set_state running
        fi
        log "adopted dxzh_qnq pid=$pid"
        return 0
    fi

    if [ ! -x "$APP" ]; then
        log "ERROR: executable missing: $APP"
        set_state error
        return 1
    fi

    if [ "$RESTARTING" = no ]; then
        set_state starting
    fi
    cd "$APP_DIR"
    if [ "$?" -ne 0 ]; then
        log "ERROR: cannot enter $APP_DIR"
        set_state error
        return 1
    fi
    : > "$APP_LOG"
    ("$APP" 2>&1 | write_app_log) &
    sleep 1
    pid=`first_app_pid`
    if [ -z "$pid" ]; then
        log "ERROR: dxzh_qnq exited during start"
        set_state error
        return 1
    fi
    echo "$pid" > "$APP_PID_FILE"
    APP_STARTED_AT=`date +%s`
    kill -0 "$pid" 2>/dev/null
    if [ "$?" -ne 0 ]; then
        rm -f "$APP_PID_FILE"
        log "ERROR: dxzh_qnq exited during start"
        set_state error
        return 1
    fi
    log "dxzh_qnq started pid=$pid"
    if [ "$RESTARTING" = no ]; then
        set_state running
    fi
    return 0
}

stop_app()
{
    if [ "$RESTARTING" = no ]; then
        set_state stopping
    fi
    pids=`app_pids`
    if [ -z "$pids" ]; then
        rm -f "$APP_PID_FILE"
        if [ "$RESTARTING" = no ]; then
            set_state stopped
        fi
        return 0
    fi

    log "stopping dxzh_qnq pid(s): $pids"
    for pid in $pids
    do
        kill -TERM "$pid" 2>/dev/null
    done

    count=0
    while [ "$count" -lt 30 ]
    do
        pids=`app_pids`
        [ -z "$pids" ] && break
        sleep 1
        count=`expr "$count" + 1`
    done

    pids=`app_pids`
    if [ -n "$pids" ]; then
        log "graceful stop timed out; sending KILL to: $pids"
        for pid in $pids
        do
            kill -KILL "$pid" 2>/dev/null
        done
        sleep 1
    fi

    pids=`app_pids`
    if [ -n "$pids" ]; then
        log "ERROR: process still running after KILL: $pids"
        set_state error
        return 1
    fi

    rm -f "$APP_PID_FILE"
    log "dxzh_qnq stopped; waiting 3 seconds for MPP release"
    sleep 3
    if [ "$RESTARTING" = no ]; then
        set_state stopped
    fi
    return 0
}

write_result()
{
    file=$1
    status=$2
    pid=$3
    message=$4
    [ -f "$file" ] || return 0
    printf '%s|%s|%s\n' "$status" "$pid" "$message" > "$file"
}

handle_request()
{
    request=$1
    action=`sed -n '1p' "$request" 2>/dev/null`
    result=`echo "$request" | sed 's/\.cmd$/.result/'`
    status=error
    pid=
    message="unknown action"

    case "$action" in
        start)
            DESIRED_STATE=running
            RESTART_FAILURES=0
            if start_app; then
                pid=`first_app_pid`
                status=success
                message=started
            else
                message="start failed"
            fi
            ;;
        stop)
            DESIRED_STATE=stopped
            if stop_app; then
                status=success
                message=stopped
            else
                message="stop failed"
            fi
            ;;
        restart)
            DESIRED_STATE=stopped
            RESTART_FAILURES=0
            RESTARTING=yes
            set_state restarting
            old_pids=`app_pids`
            if stop_app; then
                DESIRED_STATE=running
                if start_app; then
                    pid=`first_app_pid`
                    reused=no
                    for old_pid in $old_pids
                    do
                        [ "$old_pid" = "$pid" ] && reused=yes
                    done
                    if [ -n "$pid" ] && [ "$reused" = no ]; then
                        status=success
                        message=restarted
                        set_state running
                    else
                        message="new PID not observed"
                        set_state error
                    fi
                else
                    message="restart start failed"
                    set_state error
                fi
            else
                message="old process did not stop"
                set_state error
            fi
            RESTARTING=no
            ;;
    esac

    log "control action=$action status=$status pid=${pid:-none} message=$message"
    write_result "$result" "$status" "$pid" "$message"
    rm -f "$request"
}

process_requests()
{
    for request in "$CONTROL_DIR"/request.*.cmd
    do
        [ -f "$request" ] || continue
        handle_request "$request"
    done
}

zip_has_one()
{
    archive=$1
    entry=$2
    count=`unzip -l "$archive" 2>/dev/null | awk -v wanted="$entry" '$NF == wanted { n++ } END { print n + 0 }'`
    [ "$count" = 1 ]
}

extract_update()
{
    kind=$1
    archive=$2
    temporary=$3
    if [ "$kind" = program ] && [ "$(basename "$archive")" != dxzh_qnq.zip ]; then
        # The web configuration page also accepts a raw dxzh_qnq binary.
        # Copy it into a temporary file so replacement remains atomic.
        cp "$archive" "$temporary" 2>> "$WATCHDOG_LOG"
        if [ "$?" -ne 0 ] || [ ! -s "$temporary" ]; then
            rm -f "$temporary"
            return 1
        fi
    else
        if [ "$kind" = program ]; then
            entry=dxzh_qnq
        else
            entry=yolov8.om
        fi
        zip_has_one "$archive" "$entry"
        if [ "$?" -ne 0 ]; then
            return 1
        fi
        unzip -p "$archive" "$entry" > "$temporary" 2>> "$WATCHDOG_LOG"
        if [ "$?" -ne 0 ] || [ ! -s "$temporary" ]; then
            rm -f "$temporary"
            return 1
        fi
    fi
    if [ "$kind" = program ]; then
        magic=`dd if="$temporary" bs=1 count=4 2>/dev/null | od -An -tx1 | tr -d ' \n'`
        machine=`dd if="$temporary" bs=1 skip=18 count=2 2>/dev/null | od -An -tx1 | tr -d ' \n'`
        [ "$magic" = 7f454c46 ] || return 1
        [ "$machine" = b700 ] || return 1
        chmod 0755 "$temporary"
    else
        size=`wc -c < "$temporary"`
        [ "$size" -gt 1024 ] || return 1
        chmod 0644 "$temporary"
    fi
    return $?
}

health_check()
{
    kind=$1
    count=0
    while [ "$count" -lt 90 ]
    do
        pid=`first_app_pid`
        [ -n "$pid" ] || return 1
        if [ "$kind" = program ]; then
            if [ "$count" -ge 30 ] && grep -q '\[info\] dxzh_qnq build=' "$APP_LOG" 2>/dev/null; then
                return 0
            fi
        else
            if [ "$count" -ge 15 ] && grep -q '\[yolov8\] ACL inference enabled' "$APP_LOG" 2>/dev/null; then
                return 0
            fi
            grep -q '\[yolov8\] load model failed' "$APP_LOG" 2>/dev/null && return 1
        fi
        sleep 1
        count=`expr "$count" + 1`
    done
    return 1
}

mark_failed()
{
    request=$1
    reason=$2
    failed="$request.failed.`date +%s`"
    mv -f "$request" "$failed" 2>/dev/null
    printf '%s\n' "$reason" > "$FAILURE_FILE"
    log "update rejected: $reason"
}

perform_update()
{
    kind=$1
    if [ "$kind" = program ]; then
        request=$UPDATE_DIR/dxzh_qnq.pending
        if [ -f "$RECEIVED/dxzh_qnq.zip" ]; then
            archive=$RECEIVED/dxzh_qnq.zip
        else
            archive=$RECEIVED/dxzh_qnq
        fi
        target=$APP
    else
        request=$UPDATE_DIR/yolov8.pending
        archive=$RECEIVED/yolov8.zip
        target=$MODEL
    fi

    if [ ! -f "$archive" ] || [ ! -f "$target" ]; then
        mark_failed "$request" "archive or target missing"
        return 1
    fi
    directory=`dirname "$target"`
    temporary="$directory/.update.$$"
    backup="$target.rollback"
    rm -f "$temporary"
    extract_update "$kind" "$archive" "$temporary"
    if [ "$?" -ne 0 ]; then
        rm -f "$temporary"
        mark_failed "$request" "invalid update content"
        return 1
    fi

    RESTARTING=yes
    set_state restarting
    stop_app
    if [ "$?" -ne 0 ]; then
        RESTARTING=no
        mark_failed "$request" "cannot stop application"
        return 1
    fi
    cp -p "$target" "$backup.tmp.$$"
    if [ "$?" -ne 0 ] || ! mv -f "$backup.tmp.$$" "$backup"; then
        RESTARTING=no
        start_app
        mark_failed "$request" "cannot create rollback"
        return 1
    fi
    mv -f "$temporary" "$target"
    if [ "$?" -ne 0 ]; then
        RESTARTING=no
        start_app
        mark_failed "$request" "atomic replace failed"
        return 1
    fi
    sync
    attempt=1
    health=1
    while [ "$attempt" -le "$UPDATE_ATTEMPTS" ]
    do
        log "$kind update start attempt=$attempt/$UPDATE_ATTEMPTS"
        start_app
        start_result=$?
        if [ "$start_result" -eq 0 ]; then
            health_check "$kind"
            health=$?
        else
            health=1
        fi
        if [ "$health" -eq 0 ]; then
            break
        fi

        tail -n 50 "$APP_LOG" > "$FAILED_UPDATE_LOG" 2>/dev/null
        stop_app
        if [ "$attempt" -lt "$UPDATE_ATTEMPTS" ]; then
            log "$kind update health check failed on attempt=$attempt; retrying"
            sleep 2
        fi
        attempt=`expr "$attempt" + 1`
    done
    if [ "$health" -ne 0 ]; then
        cp -p "$backup" "$target.rollback.$$"
        mv -f "$target.rollback.$$" "$target"
        RESTARTING=no
        start_app
        mark_failed "$request" "health check failed after $UPDATE_ATTEMPTS attempts; rollback restored; see $FAILED_UPDATE_LOG"
        return 1
    fi

    RESTARTING=no
    set_state running
    rm -f "$FAILED_UPDATE_LOG"
    rm -f "$FAILURE_FILE"
    rm -f "$request" "$archive"
    sync
    log "$kind update succeeded; rebooting"
    reboot
    return 0
}

cleanup()
{
    trap - INT TERM EXIT
    rm -f "$READY_FILE"
    stop_app
    rmdir "$LOCK_DIR" 2>/dev/null
    exit 0
}

mkdir -p "$LOG_DIR"
if [ "$?" -ne 0 ]; then
    exit 1
fi
chmod 0755 "$LOG_DIR"
touch "$WATCHDOG_LOG" "$APP_LOG" "$LOG_DIR/onvif_web_service_error.log"
chmod 0666 "$WATCHDOG_LOG" "$APP_LOG" "$LOG_DIR/onvif_web_service_error.log"

if ! mkdir "$LOCK_DIR" 2>/dev/null; then
    log "supervisor lock already exists: $LOCK_DIR"
    exit 1
fi
trap cleanup INT TERM EXIT

mkdir -p "$UPDATE_DIR" "$CONTROL_DIR"
if [ "$?" -ne 0 ]; then
    log "ERROR: cannot create working directories"
    exit 1
fi
chmod 1733 "$CONTROL_DIR"
echo "$$" > "$READY_FILE"
if [ "$?" -ne 0 ]; then
    log "ERROR: cannot write $READY_FILE"
    exit 1
fi

set_state starting
start_app

while :
do
    process_requests
    if [ "$DESIRED_STATE" = stopped ]; then
        pids=`app_pids`
        if [ -n "$pids" ]; then
            stop_app
        fi
    elif [ -f "$UPDATE_DIR/dxzh_qnq.pending" ]; then
        perform_update program
    elif [ -f "$UPDATE_DIR/yolov8.pending" ]; then
        perform_update model
    else
        pid=`first_app_pid`
        if [ -n "$pid" ]; then
            now=`date +%s`
            if [ "$APP_STARTED_AT" -gt 0 ] && [ `expr "$now" - "$APP_STARTED_AT"` -ge 60 ]; then
                RESTART_FAILURES=0
            fi
        else
            RESTART_FAILURES=`expr "$RESTART_FAILURES" + 1`
            if [ "$RESTART_FAILURES" -ge "$MAX_RESTART_FAILURES" ]; then
                log "ERROR: dxzh_qnq failed to start $MAX_RESTART_FAILURES times; automatic restart disabled"
                DESIRED_STATE=stopped
                set_state error
            else
                delay=`expr 30 \* "$RESTART_FAILURES"`
                [ "$delay" -gt 300 ] && delay=300
                log "dxzh_qnq exited; restart attempt=$RESTART_FAILURES in ${delay}s"
                sleep "$delay"
                start_app
            fi
        fi
    fi
    trim_log "$WATCHDOG_LOG" 50
    sleep 2
done
