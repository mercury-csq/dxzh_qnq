#!/bin/sh
# 云台（PTZ）控制接口
#
# 前端“实时预览”页的云台面板统一 POST 到本脚本（x-www-form-urlencoded）：
#   action=move&dir=up|down|left|right|upleft|upright|downleft|downright&speed=1..8
#   action=stop
#   action=zoom&dir=in|out&speed=1..8
#   action=focus&dir=in|out&speed=1..8
#   action=iris&dir=in|out&speed=1..8
#   action=preset_goto|preset_set|preset_del&preset=1..8
#   action=cruise_start|cruise_stop|cruise_set|cruise_del&cruise=1..8
#   action=light_on|light_off
#   action=wiper_on|wiper_off
#   action=snapshot                      # 抓拍当前帧为 JPEG
#   action=record_start|record_stop      # 手动录像开始/停止（MPEG-TS）
#   action=record_status                 # 查询录像状态与文件路径
#
# 本脚本只做参数校验和转发，实际动作由主程序 dxzh_qnq 执行：
#   校验通过后把一行 "k=v&k=v" 写入本机 Unix domain socket
#   （默认 /tmp/dxzh_qnq_ptz.sock），主程序回写一行 "status=xxx&message=yyy"，
#   本脚本再转换成网页需要的 JSON。脚本不直连摄像机，避免自行维护 ONVIF 会话与巡航状态。

QUERY_STRING=$(cat)
action=$(echo "$QUERY_STRING" | sed -n 's/.*action=\([^&]*\).*/\1/p')
dir=$(echo "$QUERY_STRING" | sed -n 's/.*dir=\([^&]*\).*/\1/p')
speed=$(echo "$QUERY_STRING" | sed -n 's/.*speed=\([^&]*\).*/\1/p')
preset=$(echo "$QUERY_STRING" | sed -n 's/.*preset=\([^&]*\).*/\1/p')
cruise=$(echo "$QUERY_STRING" | sed -n 's/.*cruise=\([^&]*\).*/\1/p')

printf "Content-Type: application/json\r\n"
printf "\r\n"

valid_dir() {
    case "$1" in
        up|down|left|right|upleft|upright|downleft|downright) return 0 ;;
        *) return 1 ;;
    esac
}

valid_io() {
    case "$1" in
        in|out) return 0 ;;
        *) return 1 ;;
    esac
}

valid_no() {
    case "$1" in
        [1-8]) return 0 ;;
        *) return 1 ;;
    esac
}

# 输出网页需要的 JSON；message 中不含双引号与反斜杠。
reply() {
    printf '{"status":"%s","message":"%s"}' "$1" "$2"
}

case "$action" in
    move)
        valid_dir "$dir" || { reply error "方向参数非法"; exit 1; }
        ;;
    zoom|focus|iris)
        valid_io "$dir" || { reply error "dir 只支持 in/out"; exit 1; }
        ;;
    stop)
        ;;
    preset_goto|preset_set|preset_del)
        valid_no "$preset" || { reply error "预置点编号需为 1~8"; exit 1; }
        ;;
    cruise_start|cruise_stop|cruise_set|cruise_del)
        valid_no "$cruise" || { reply error "巡航路径编号需为 1~8"; exit 1; }
        ;;
    light_on|light_off|wiper_on|wiper_off)
        ;;
    snapshot|record_start|record_stop|record_status)
        ;;
    *)
        reply error "未知动作"
        exit 1
        ;;
esac

# ------------------------------------------------------------
# 转发到主程序的本机 Unix domain socket
# ------------------------------------------------------------
PTZ_SOCKET="${PTZ_SOCKET:-/tmp/dxzh_qnq_ptz.sock}"

REQUEST="action=$action"
[ -n "$dir" ] && REQUEST="$REQUEST&dir=$dir"
[ -n "$speed" ] && REQUEST="$REQUEST&speed=$speed"
[ -n "$preset" ] && REQUEST="$REQUEST&preset=$preset"
[ -n "$cruise" ] && REQUEST="$REQUEST&cruise=$cruise"

# 主程序未运行（或异常退出）时 socket 文件不存在，直接给出明确提示。
if [ ! -S "$PTZ_SOCKET" ]; then
    reply error "云台服务未运行（缺少 $PTZ_SOCKET）"
    exit 1
fi

# 优先使用随程序一起构建的 ptz_cli：板上 BusyBox 的 nc 多数版本不支持 -U
# （Unix domain socket），ptz_cli 是同一套代码编译的小客户端，最稳妥。
# 若未部署 ptz_cli，再依次尝试 nc -U 和 socat。
RESPONSE=""
PTZ_CLI="${PTZ_CLI:-$(dirname "$0")/ptz_cli}"
if [ -x "$PTZ_CLI" ]; then
    RESPONSE=$("$PTZ_CLI" "$REQUEST" 2>/dev/null)
fi
if [ -z "$RESPONSE" ] && command -v ptz_cli >/dev/null 2>&1; then
    RESPONSE=$(ptz_cli "$REQUEST" 2>/dev/null)
fi
if [ -z "$RESPONSE" ] && command -v nc >/dev/null 2>&1; then
    RESPONSE=$(printf '%s\n' "$REQUEST" | nc -U -w 3 "$PTZ_SOCKET" 2>/dev/null)
fi
if [ -z "$RESPONSE" ] && command -v socat >/dev/null 2>&1; then
    RESPONSE=$(printf '%s\n' "$REQUEST" | socat -t 3 - UNIX-CONNECT:"$PTZ_SOCKET" 2>/dev/null)
fi

if [ -z "$RESPONSE" ]; then
    reply error "云台服务无响应（socket 存在但连接失败）"
    exit 1
fi

STATUS=$(printf '%s' "$RESPONSE" | sed -n 's/.*status=\([^&]*\).*/\1/p')
MESSAGE=$(printf '%s' "$RESPONSE" | sed -n 's/.*message=\([^&]*\).*/\1/p' | tr -d '"')
[ -z "$STATUS" ] && STATUS=error
[ -z "$MESSAGE" ] && MESSAGE="无返回信息"

reply "$STATUS" "$MESSAGE"
