#!/bin/sh
# 报警日志查询接口
#
# 数据来源：/opt/sample/svp/log/alarm.log，每行格式「时间|事件|详情」。
# 前端日志页「报警日志」表格通过本脚本读取，支持时间区间筛选：
#   action=read&start=2026-12-29 00:00&end=2026-12-29 23:59&lines=500
#   action=clear
# 时间参数中的空格由前端编码为 %20 或 _，这里统一还原；不传则不限。

QUERY_STRING=$(cat)
action=$(echo "$QUERY_STRING" | sed -n 's/.*action=\([^&]*\).*/\1/p')
start=$(echo "$QUERY_STRING" | sed -n 's/.*start=\([^&]*\).*/\1/p')
end=$(echo "$QUERY_STRING" | sed -n 's/.*end=\([^&]*\).*/\1/p')
lines=$(echo "$QUERY_STRING" | sed -n 's/.*lines=\([^&]*\).*/\1/p')

ALARM_LOG="${ALARM_LOG:-/opt/sample/svp/log/alarm.log}"
[ -z "$lines" ] && lines=500

# 还原时间参数中的空格，兼容 %20、+ 与前端使用的 _ 占位。
decode_time() {
    printf '%s' "$1" | sed 's/%20/ /g; s/+/ /g; s/_/ /g'
}
START=$(decode_time "$start")
END=$(decode_time "$end")

printf "Content-Type: application/json\r\n"
printf "\r\n"

case "$action" in
    read)
        if [ ! -f "$ALARM_LOG" ]; then
            printf '{"status":"success","total":0,"items":[]}'
            exit 0
        fi
        # 倒序取最近 N 条后再按时间过滤，避免整文件扫描。
        printf '{"status":"success","items":['
        tail -n "$lines" "$ALARM_LOG" 2>/dev/null | awk -F'|' -v start="$START" -v end="$END" '
            {
                time = $1
                if (start != "" && time < start) next
                if (end != "" && time > end) next
                event = $2
                detail = $3
                gsub(/\\/, "\\\\", event); gsub(/"/, "\\\"", event)
                gsub(/\\/, "\\\\", detail); gsub(/"/, "\\\"", detail)
                gsub(/\r/, "", detail); gsub(/\t/, " ", detail)
                printf "%s{\"time\":\"%s\",\"event\":\"%s\",\"detail\":\"%s\"}", (n++ ? "," : ""), time, event, detail
            }
            END { printf "],\"total\":%d}", n + 0 }
        '
        ;;
    clear)
        if [ -f "$ALARM_LOG" ]; then
            > "$ALARM_LOG"
        fi
        printf '{"status":"success","message":"报警日志已清空"}'
        ;;
    *)
        printf '{"status":"error","message":"未知操作"}'
        ;;
esac
