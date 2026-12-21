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
#
# 参数校验已生效，底层控制尚未接入，统一返回 status=pending，
# 网页据此提示“接口未就绪”。补齐实现时只需替换文件末尾的 TODO 分支。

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

case "$action" in
    move)
        valid_dir "$dir" || { printf '{"status":"error","message":"方向参数非法"}'; exit 1; }
        ;;
    zoom|focus|iris)
        valid_io "$dir" || { printf '{"status":"error","message":"dir 只支持 in/out"}'; exit 1; }
        ;;
    stop)
        ;;
    preset_goto|preset_set|preset_del)
        valid_no "$preset" || { printf '{"status":"error","message":"预置点编号需为 1~8"}'; exit 1; }
        ;;
    cruise_start|cruise_stop|cruise_set|cruise_del)
        valid_no "$cruise" || { printf '{"status":"error","message":"巡航路径编号需为 1~8"}'; exit 1; }
        ;;
    light_on|light_off|wiper_on|wiper_off)
        ;;
    *)
        printf '{"status":"error","message":"未知动作"}'
        exit 1
        ;;
esac

# ------------------------------------------------------------
# TODO: 实际控制待补充
#   方案一：调用 ONVIF PTZ（ContinuousMove / Stop / GotoPreset）；
#   方案二：向主程序控制通道下发指令（如 UDP 控制口或 /tmp 命令文件），
#           由业务进程驱动电机。
# 实现后此处返回 {"status":"success","message":"..."}。
# ------------------------------------------------------------
printf '{"status":"pending","action":"%s","message":"云台控制接口已定义，底层控制待补充"}' "$action"
