#!/bin/sh

# 读取 POST 请求体
QUERY_STRING=$(cat)
action=$(echo "$QUERY_STRING" | sed -n 's/.*action=\([^&]*\).*/\1/p')
lines=$(echo "$QUERY_STRING" | sed -n 's/.*lines=\([^&]*\).*/\1/p')
[ -z "$lines" ] && lines=100

LOG_FILE="/opt/sample/svp/log/onvif.log"
printf "Content-Type: application/json\r\n"
printf "\r\n"

case "$action" in
    read)
        if [ ! -f "$LOG_FILE" ]; then
            printf '{"status":"success","data":"日志文件不存在"}'
            exit 0
        fi
        # 根据行数决定读取方式：0 表示全部
        # Escape each line while it is written so large log files do not need
        # to be stored in one shell variable. JSON strings must also escape
        # control characters such as CR and TAB, which are common in logs.
        printf '{"status":"success","data":"'
        escape_log() {
            awk '
            {
                line = $0
                gsub(/\\/, "\\\\", line)
                gsub(/"/, "\\\"", line)
                gsub(/\r/, "\\r", line)
                gsub(/\t/, "\\t", line)
                gsub(/\b/, "\\b", line)
                gsub(/\f/, "\\f", line)
                gsub(/\v/, "\\u000b", line)
                gsub(/\033/, "\\u001b", line)
                printf "%s\\n", line
            }
            '
        }
        if [ "$lines" -eq 0 ]; then
            cat "$LOG_FILE" 2>/dev/null | escape_log
        else
            tail -n "$lines" "$LOG_FILE" 2>/dev/null | escape_log
        fi
        printf '"}'
        ;;
    clear)
        > "$LOG_FILE"
        printf '{"status":"success","message":"日志已清空"}'
        ;;
    *)
        printf '{"status":"error","message":"未知操作"}'
        ;;
esac
