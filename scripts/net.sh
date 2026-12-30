#!/bin/sh

# 网络详情和 4G 控制 CGI。只接受白名单动作，所有输出均为 JSON。
QUERY_STRING=$(cat)
param() {
    printf '%s' "$QUERY_STRING" | awk -v key="$1=" 'BEGIN { RS="&" } index($0, key)==1 {
        print substr($0, length(key)+1); exit
    }'
}
action=$(param action)
apn=$(param apn)
ip_arg=$(param ip)

printf 'Content-Type: application/json\r\n\r\n'

json_escape() {
    printf '%s' "$1" | awk '
        NR > 1 { printf "\\n" }
        {
            for (i = 1; i <= length($0); i++) {
                c = substr($0, i, 1)
                if (c == "\\" || c == "\"") printf "\\%s", c
                else if (c == "\t") printf "\\t"
                else if (c == "\r") printf "\\r"
                else if (c !~ /[[:cntrl:]]/) printf "%s", c
            }
        }'
}

read_value() {
    [ -r "$1" ] && tr -d '\r\n' < "$1" || printf ''
}

config_value() {
    [ -r "$apn_file" ] && sed -n "s/^$1=//p" "$apn_file" | head -1
}

save_config_value() {
    key=$1
    value=$2
    tmp=$(mktemp "$apn_file.XXXXXX") || return 1
    if [ -r "$apn_file" ]; then
        awk -F= -v key="$key" -v value="$value" '
            $1 == key { if (!written) print key "=" value; written=1; next }
            { print }
            END { if (!written) print key "=" value }
        ' "$apn_file" > "$tmp"
    else
        printf '%s=%s\n' "$key" "$value" > "$tmp"
    fi
    if chmod 0644 "$tmp" && mv -f "$tmp" "$apn_file"; then
        return 0
    fi
    rm -f "$tmp"
    return 1
}

interface_json() {
    iface=$1
    exists=false
    [ -d "/sys/class/net/$iface" ] && exists=true
    link=$(read_value "/sys/class/net/$iface/operstate")
    state=$(ip -o link show dev "$iface" 2>/dev/null | awk -F '[<>]' '{ if ($2 ~ /(^|,)UP(,|$)/) print "UP"; else print "DOWN" }')
    mac=$(read_value "/sys/class/net/$iface/address")
    addresses=$(ip -o -4 addr show dev "$iface" 2>/dev/null)
    ipv4=$(printf '%s\n' "$addresses" | awk '$3=="inet" { split($4, a, "/"); printf "%s%s", sep, a[1]; sep=", " }')
    netmask=$(printf '%s\n' "$addresses" | awk '
    BEGIN { split("0 128 192 224 240 248 252 254 255", masks, " ") }
    $3=="inet" {
        split($4, a, "/"); n=a[2]; printf "%s", sep; sep=", "
        for (i=0; i<4; i++) {
            bits=(n>=8 ? 8 : (n>0 ? n : 0))
            printf "%s%s", (i ? "." : ""), masks[bits+1]; n-=8
        }
    }')
    broadcast=$(printf '%s\n' "$addresses" | awk '{ for(i=5;i<NF;i++) if ($i=="brd") { printf "%s%s", sep, $(i+1); sep=", " } }')
    ipv6=$(ip -o -6 addr show dev "$iface" 2>/dev/null | awk '$3=="inet6" { printf "%s%s", sep, $4; sep=", " }')
    gateway=$(ip -4 route show default dev "$iface" 2>/dev/null | awk '$2=="via" { printf "%s%s", sep, $3; sep=", " }')
    gateway6=$(ip -6 route show default dev "$iface" 2>/dev/null | awk '$2=="via" { printf "%s%s", sep, $3; sep=", " }')
    printf '"%s":{"exists":%s,"link":"%s","state":"%s","mac":"%s","ipv4":"%s","netmask":"%s","broadcast":"%s","ipv6":"%s","gateway":"%s","gateway6":"%s"}' \
        "$iface" "$exists" "$(json_escape "$link")" "$(json_escape "$state")" "$(json_escape "$mac")" \
        "$(json_escape "$ipv4")" "$(json_escape "$netmask")" "$(json_escape "$broadcast")" \
        "$(json_escape "$ipv6")" "$(json_escape "$gateway")" "$(json_escape "$gateway6")"
}

apn_file=/opt/sample/svp/cellular.conf
default_apn=CHN-TELECOM

case "$action" in
    status)
        printf '{"status":"success","data":{'
        interface_json eth0; printf ','; interface_json eth1; printf ','; interface_json wlan0
        dns=$(awk '$1=="nameserver" { printf "%s%s", sep, $2; sep=", " }' /etc/resolv.conf 2>/dev/null)
        printf '},"dns":"%s"}\n' "$(json_escape "$dns")"
        ;;
    modem)
        current_apn=
        current_apn=$(config_value APN)
        [ -n "$current_apn" ] || current_apn=$(read_value /tmp/4g_apn)
        [ -n "$current_apn" ] || current_apn=${CELLULAR_APN:-$default_apn}
        iccid=$(read_value /tmp/4g_iccid)
        dial=$(read_value /tmp/4g_dial_state)
        eth1_ip=$(ip -o -4 addr show dev eth1 2>/dev/null | awk '$3=="inet" {print $4; exit}')
        if [ -n "$eth1_ip" ]; then
            dial=1
        else
            case "$dial" in 2) ;; 0|1) dial=0 ;; *) dial=0 ;; esac
        fi
        printf '{"status":"success","data":{"apn":"%s","iccid":"%s","dial":%s}}\n' \
            "$(json_escape "$current_apn")" "$(json_escape "$iccid")" "$dial"
        ;;
    set_apn)
        case "$apn" in
            ''|*[!A-Za-z0-9._-]*) printf '{"status":"error","message":"APN 格式非法"}\n'; exit 1 ;;
        esac
        if [ "${#apn}" -gt 100 ]; then
            printf '{"status":"error","message":"APN 最长为 100 个字符"}\n'
            exit 1
        fi
        if save_config_value APN "$apn"; then
            printf '{"status":"success","message":"APN 保存成功"}\n'
        else
            printf '{"status":"error","message":"APN 保存失败"}\n'
        fi
        ;;
    up|down|restart)
        if [ "$action" != up ]; then
            if ! ifconfig eth1 down >/dev/null 2>&1; then
                printf '{"status":"error","message":"无法关闭 eth1"}\n'
                exit 1
            fi
            pids=$(ps | awk '/[u]dhcpc/ { for(i=2;i<NF;i++) if ($i=="-i" && $(i+1)=="eth1") { print $1; break } }')
            for pid in $pids; do kill "$pid" 2>/dev/null; done
        fi
        if [ "$action" = down ]; then
            printf '{"status":"success","data":"eth1 已关闭"}\n'
        elif ifconfig eth1 up >/dev/null 2>&1 && udhcpc -i eth1 -b >/dev/null 2>&1; then
            printf '{"status":"success","data":"eth1 已启用，正在获取地址"}\n'
        else
            printf '{"status":"error","message":"无法启用 eth1 或启动 DHCP"}\n'
        fi
        ;;
    signal)
        value=$(read_value /tmp/4g_signal_strength)
        case "$value" in
            [0-9]|[0-9][0-9]|100) printf '{"status":"success","data":"%s"}\n' "$value" ;;
            *) printf '{"status":"error","message":"暂无数据"}\n' ;;
        esac
        ;;
    wifi)
        if [ -x /opt/sample/ws73/wifi_sta.sh ]; then
            result=$(cd /opt/sample/ws73 && ./wifi_sta.sh 0 2>&1)
            printf '{"status":"success","data":"%s"}\n' "$(json_escape "$result")"
        else
            printf '{"status":"error","message":"WiFi 启动脚本不可用"}\n'
        fi
        ;;
    ping)
        [ -n "$ip_arg" ] || ip_arg=8.8.8.8
        ip_arg=$(printf '%s' "$ip_arg" | sed 's/%3[Aa]/:/g')
        case "$ip_arg" in
            -*|*[!A-Za-z0-9.:-]*) printf '{"status":"error","message":"目标地址格式非法"}\n'; exit 1 ;;
        esac
        result=$(ping -c 4 -W 2 "$ip_arg" 2>&1)
        printf '{"status":"success","data":"%s"}\n' "$(json_escape "$result")"
        ;;
    *) printf '{"status":"error","message":"未知操作"}\n' ;;
esac
