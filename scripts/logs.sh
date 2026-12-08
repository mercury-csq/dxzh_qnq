#!/bin/sh
echo "Content-Type: application/json"
echo

read QUERY_STRING
eval $(echo "$QUERY_STRING" | sed 's/&/ /g')

LOG_FILE="${file:-/opt/sample/svp/log/onvif_web_service_error.log}"
LINES="${lines:-50}"

if [ "$LINES" = "clear" ]; then
    > "$LOG_FILE"
    echo "{\"status\":\"success\",\"message\":\"日志已清空\"}"
    exit 0
fi

if [ ! -f "$LOG_FILE" ]; then
    echo "{\"status\":\"error\",\"message\":\"日志文件不存在\"}"
    exit 1
fi

DATA=$(tail -n "$LINES" "$LOG_FILE" | sed 's/"/\\"/g' | awk '{printf "%s\\n", $0}')
echo "{\"status\":\"success\",\"data\":\"$DATA\"}"
