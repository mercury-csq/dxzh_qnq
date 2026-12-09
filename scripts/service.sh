#!/bin/sh

LOG_DIR=/opt/sample/svp/log
mkdir -p "$LOG_DIR"
# Keep CGI/control diagnostics bounded before appending this request's output.
if [ -f "$LOG_DIR/onvif_web_service_error.log" ]; then
    tail -n 50 "$LOG_DIR/onvif_web_service_error.log" > "$LOG_DIR/onvif_web_service_error.log.tmp.$$" && \
        mv -f "$LOG_DIR/onvif_web_service_error.log.tmp.$$" "$LOG_DIR/onvif_web_service_error.log"
fi
exec 2>>"$LOG_DIR/onvif_web_service_error.log"
trim_web_log()
{
    tail -n 50 "$LOG_DIR/onvif_web_service_error.log" > "$LOG_DIR/onvif_web_service_error.log.tmp.$$" && \
        cat "$LOG_DIR/onvif_web_service_error.log.tmp.$$" > "$LOG_DIR/onvif_web_service_error.log"
    rm -f "$LOG_DIR/onvif_web_service_error.log.tmp.$$"
}
trap trim_web_log EXIT
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

SERVICE_CTL=/etc/init.d/S99dxzh_qnq
APP_DIR=/opt/sample/svp
RECEIVED_DIR=$APP_DIR/received_files
UPDATE_DIR=$APP_DIR/.update
FAILURE_FILE=/var/run/onvif_update.failure
# Maximum decoded upgrade binary size. Override in the CGI environment when
# a larger application is deployed, for example 134217728 for 128 MiB.
: ${MAX_UPGRADE_SIZE:=67108864}
MAX_UPGRADE_ENCODED_SIZE=$(( (MAX_UPGRADE_SIZE + 2) / 3 * 4 + 1024 ))

printf 'Content-Type: application/json\r\n'
printf '\r\n'

json_escape()
{
    printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g; s/[[:cntrl:]]/ /g'
}

json_escape_multiline()
{
    # JSON requires physical newlines in a string to be escaped as \\n.
    printf '%s' "$1" | tr '\t\r' '  ' | sed 's/\\/\\\\/g; s/"/\\"/g' | \
        sed ':a;N;$!ba;s/\n/\\n/g'
}

reply()
{
    result=$1
    message=$2
    printf '{"status":"%s","message":"%s"}' "$result" "$(json_escape "$message")"
}

url_decode()
{
    value=$1
    value=$(printf '%s' "$value" | sed 's/+/ /g; s/%/\\x/g')
    printf '%b' "$value"
}

read_status()
{
    status_output=$($SERVICE_CTL status 2>/dev/null)
    SERVICE_STATUS=${status_output%%|*}
    if [ "$status_output" = "$SERVICE_STATUS" ]; then
        SERVICE_PID=
    else
        SERVICE_PID=${status_output#*|}
    fi
    case "$SERVICE_STATUS" in
        running|starting|stopping|restarting|error|stopped) ;;
        *) SERVICE_STATUS=stopped; SERVICE_PID= ;;
    esac
}

wait_for_status()
{
    wanted=$1
    limit=$2
    elapsed=0
    while [ "$elapsed" -lt "$limit" ]; do
        read_status
        if [ "$SERVICE_STATUS" = "$wanted" ]; then
            return 0
        fi
        sleep 1
        elapsed=$((elapsed + 1))
    done
    return 1
}

run_control()
{
    control_action=$1
    CONTROL_OUTPUT=$($SERVICE_CTL "$control_action" 2>&1)
    CONTROL_RESULT=$?
    if [ -n "$CONTROL_OUTPUT" ]; then
        printf '%s action=%s uid=%s output=%s\n' "$(date '+%Y-%m-%d %H:%M:%S')" \
            "$control_action" "$(id -u 2>/dev/null)" "$CONTROL_OUTPUT" \
            >> "$LOG_DIR/onvif_web_service_error.log"
    fi
    return "$CONTROL_RESULT"
}

IS_BINARY_UPLOAD=false
media_type=${CONTENT_TYPE%%;*}
if [ "$REQUEST_METHOD" = POST ] && [ "$media_type" = application/octet-stream ]; then
    IS_BINARY_UPLOAD=true
    request_params=$QUERY_STRING
    request_body=
else
    case "$CONTENT_LENGTH" in
        ''|*[!0-9]*) ;;
        *)
            if [ "$media_type" = application/x-www-form-urlencoded ] && [ "$CONTENT_LENGTH" -gt 1048576 ]; then
                reply error "Upgrade page is outdated; hard-refresh the page and upload again"
                exit 1
            fi
            ;;
    esac
    request_body=$(cat)
    request_params=$request_body
fi
raw_action=$(printf '%s' "$request_params" | sed -n 's/.*action=\([^&]*\).*/\1/p')
raw_service=$(printf '%s' "$request_params" | sed -n 's/.*service=\([^&]*\).*/\1/p')
action=$(url_decode "$raw_action")
service=$(url_decode "$raw_service")

if [ "$action" != reboot ] && [ ! -x "$SERVICE_CTL" ]; then
    reply error "Service controller is missing or not executable: $SERVICE_CTL"
    exit 1
fi

case "$action" in
    reboot)
        if [ "$service" != dxzh_qnq ]; then
            reply error "Unknown service: $service"
            exit 1
        fi
        # Return the CGI response before restarting the device.
        (sleep 1; /sbin/reboot) >/dev/null 2>&1 &
        reply success "系统即将重启"
        ;;
    list)
        read_status
        printf '{"status":"success","data":[{"name":"dxzh_qnq","status":"%s","pid":"%s"}]}' \
            "$SERVICE_STATUS" "$SERVICE_PID"
        ;;
    start)
        if [ "$service" != dxzh_qnq ]; then
            reply error "Unknown service: $service"
            exit 1
        fi
        read_status
        if [ "$SERVICE_STATUS" = running ]; then
            reply error "dxzh_qnq is already running (PID: $SERVICE_PID)"
            exit 1
        fi
        if ! run_control start; then
            reply error "Failed to start dxzh_qnq: $CONTROL_OUTPUT"
            exit 1
        fi
        if wait_for_status running 30; then
            reply success "dxzh_qnq started (PID: $SERVICE_PID)"
        else
            reply error "Start timed out; check $LOG_DIR/onvif_watchdog.log and $LOG_DIR/onvif.log"
            exit 1
        fi
        ;;
    stop)
        if [ "$service" != dxzh_qnq ]; then
            reply error "Unknown service: $service"
            exit 1
        fi
        read_status
        if [ "$SERVICE_STATUS" = stopped ]; then
            reply success "dxzh_qnq is already stopped"
            exit 0
        fi
        if ! run_control stop; then
            reply error "Failed to stop dxzh_qnq: $CONTROL_OUTPUT"
            exit 1
        fi
        if wait_for_status stopped 5; then
            reply success "dxzh_qnq stopped gracefully"
        else
            reply error "Stop did not complete; check $LOG_DIR/onvif_watchdog.log"
            exit 1
        fi
        ;;
    restart)
        if [ "$service" != dxzh_qnq ]; then
            reply error "Unknown service: $service"
            exit 1
        fi
        if ! run_control restart; then
            reply error "Failed to restart dxzh_qnq: $CONTROL_OUTPUT"
            exit 1
        fi
        reply success "dxzh_qnq restart requested; poll status until running"
        ;;
    status)
        if [ "$service" != dxzh_qnq ]; then
            reply error "Unknown service: $service"
            exit 1
        fi
        read_status
        if [ "$SERVICE_STATUS" = running ]; then
            reply success "dxzh_qnq is running (PID: $SERVICE_PID)"
        elif [ "$SERVICE_STATUS" = starting ]; then
            reply success "onvif supervisor is running; application is starting"
        elif [ "$SERVICE_STATUS" = restarting ]; then
            reply success "dxzh_qnq is restarting"
        elif [ "$SERVICE_STATUS" = stopping ]; then
            reply success "dxzh_qnq is stopping"
        elif [ "$SERVICE_STATUS" = error ]; then
            reply error "dxzh_qnq supervisor reported an error; check $LOG_DIR/onvif_watchdog.log"
        else
            reply success "dxzh_qnq is stopped"
        fi
        ;;
    upgrade_status)
        if [ "$service" != dxzh_qnq ]; then
            reply error "Unknown service: $service"
            exit 1
        fi
        read_status
        pending=false
        [ -f "$UPDATE_DIR/dxzh_qnq.pending" ] && pending=true
        latest_failed=
        for failed_file in "$UPDATE_DIR"/dxzh_qnq.pending.failed.*; do
            [ -f "$failed_file" ] || continue
            latest_failed=$failed_file
            break
        done
        failure_reason=$(cat "$FAILURE_FILE" 2>/dev/null)
        # Preserve source log line boundaries for the UI.
        watchdog_log_lines=$(tail -n 50 "$LOG_DIR/onvif_watchdog.log" 2>/dev/null)
        web_log_lines=$(tail -n 50 "$LOG_DIR/onvif_web_service_error.log" 2>/dev/null)
        combined_log=$(printf 'watchdog:\n%s\nweb:\n%s' "$watchdog_log_lines" "$web_log_lines")
        printf '{"status":"success","data":{"service_status":"%s","pending":%s,"failed":"%s","failure_reason":"%s","log":"%s"}}' \
            "$SERVICE_STATUS" "$pending" "$(json_escape "$latest_failed")" "$(json_escape "$failure_reason")" "$(json_escape_multiline "$combined_log")"
        ;;
    upgrade)
        if [ "$service" != dxzh_qnq ]; then
            reply error "Unknown service: $service"
            exit 1
        fi

        raw_filename=$(printf '%s' "$request_params" | sed -n 's/.*filename=\([^&]*\).*/\1/p')
        filename=$(url_decode "$raw_filename")
        case "$filename" in
            dxzh_qnq|dxzh_qnq.zip) ;;
            *) reply error "Upgrade file must be named dxzh_qnq or dxzh_qnq.zip"; exit 1 ;;
        esac
        if [ "$IS_BINARY_UPLOAD" = true ]; then
            case "$CONTENT_LENGTH" in
                ''|*[!0-9]*) reply error "Missing or invalid upload size"; exit 1 ;;
            esac
            if [ "$CONTENT_LENGTH" -le 0 ]; then
                reply error "Upgrade file is empty"
                exit 1
            fi
            if [ "$CONTENT_LENGTH" -gt "$MAX_UPGRADE_SIZE" ]; then
                reply error "Upgrade file is too large (maximum $MAX_UPGRADE_SIZE bytes)"
                exit 1
            fi
        else
            raw_content=$(printf '%s' "$request_body" | sed -n 's/.*content=\([^&]*\).*/\1/p')
            content=$(url_decode "$raw_content")
            if [ -z "$content" ]; then
                reply error "Upgrade file is empty"
                exit 1
            fi
            encoded_size=$(printf '%s' "$content" | wc -c)
            if [ "$encoded_size" -gt "$MAX_UPGRADE_ENCODED_SIZE" ]; then
                reply error "Upgrade file is too large (maximum $MAX_UPGRADE_SIZE bytes)"
                exit 1
            fi
        fi
        read_status
        if [ "$SERVICE_STATUS" != running ]; then
            reply error "dxzh_qnq must be running before an upgrade (current: $SERVICE_STATUS)"
            exit 1
        fi
        if [ -f "$UPDATE_DIR/dxzh_qnq.pending" ]; then
            reply error "An dxzh_qnq upgrade is already pending"
            exit 1
        fi
        if ! mkdir -p "$RECEIVED_DIR" "$UPDATE_DIR"; then
            reply error "Cannot create upgrade directories"
            exit 1
        fi

        if [ "$filename" = dxzh_qnq.zip ]; then
            target="$RECEIVED_DIR/dxzh_qnq.zip"
            other_target="$RECEIVED_DIR/dxzh_qnq"
        else
            target="$RECEIVED_DIR/dxzh_qnq"
            other_target="$RECEIVED_DIR/dxzh_qnq.zip"
        fi
        temporary="$target.upload.$$"
        rm -f "$temporary"
        if [ "$IS_BINARY_UPLOAD" = true ]; then
            cat > "$temporary" 2>>"$LOG_DIR/onvif_web_service_error.log"
            upload_result=$?
            received_size=$(wc -c < "$temporary" 2>/dev/null)
            case "$received_size" in
                ''|*[!0-9]*) upload_result=1 ;;
            esac
            if [ "$upload_result" -ne 0 ] || [ ! -s "$temporary" ] || [ "$received_size" -ne "$CONTENT_LENGTH" ]; then
                rm -f "$temporary"
                reply error "Incomplete binary upload"
                exit 1
            fi
        else
            printf '%s' "$content" | base64 -d > "$temporary" 2>>"$LOG_DIR/onvif_web_service_error.log"
            if [ "$?" -ne 0 ] || [ ! -s "$temporary" ]; then
                rm -f "$temporary"
                reply error "Invalid base64 upload"
                exit 1
            fi
        fi
        # Keep exactly one candidate so a stale file cannot be selected by
        # the supervisor during this upgrade. Do this after decoding so a
        # failed upload does not remove an older, valid staged file.
        rm -f "$other_target"
        if ! mv -f "$temporary" "$target"; then
            rm -f "$temporary"
            reply error "Cannot publish upgrade file"
            exit 1
        fi
        # A new upload starts a new transaction; do not report an old
        # supervisor failure as the result of this upgrade.
        rm -f "$UPDATE_DIR"/dxzh_qnq.pending.failed.* "$FAILURE_FILE"
        if ! : > "$UPDATE_DIR/dxzh_qnq.pending"; then
            rm -f "$target"
            reply error "Cannot queue upgrade"
            exit 1
        fi
        sync
        reply success "Upgrade uploaded; supervisor will validate, replace, health-check, and reboot"
        ;;
    *)
        reply error "Unknown action: $action"
        exit 1
        ;;
esac
