#!/bin/sh

# 读取 POST 请求体
QUERY_STRING=$(cat)
action=$(echo "$QUERY_STRING" | sed -n 's/.*action=\([^&]*\).*/\1/p')
file=$(echo "$QUERY_STRING" | sed -n 's/.*file=\([^&]*\).*/\1/p')
content=$(echo "$QUERY_STRING" | sed -n 's/.*content=\(.*\)/\1/p' | sed 's/+/ /g; s/%/\\x/g' | xargs -0 printf "%b" 2>/dev/null)

# 输出 HTTP 头
printf "Content-Type: application/json\r\n"
printf "\r\n"

# 安全限制：只允许操作指定目录下的文件
BASE_DIR="/opt/sample/svp"
ALLOWED_FILES="device.conf rtsp_auth.conf udp_online.conf SPC865_config.json alarm.conf"

# 检查文件名是否合法
is_allowed() {
    for f in $ALLOWED_FILES; do
        if [ "$f" = "$file" ]; then
            return 0
        fi
    done
    return 1
}

if ! is_allowed; then
    printf '{"status":"error","message":"不允许操作该文件"}'
    exit 1
fi

FILE_PATH="$BASE_DIR/$file"

case "$action" in
    read)
        if [ ! -f "$FILE_PATH" ]; then
            printf '{"status":"error","message":"文件不存在"}'
            exit 1
        fi
        # 转义 JSON 字符时逐字符处理，避免 awk 实现对 gsub 反斜杠的差异。
        ESCAPED=$(awk '
            NR > 1 { printf "\\n" }
            {
                for (i = 1; i <= length($0); i++) {
                    char = substr($0, i, 1)
                    if (char == "\\") printf "\\\\"
                    else if (char == "\"") printf "\\\""
                    else if (char == "\t") printf "\\t"
                    else if (char == "\r") printf "\\r"
                    else printf "%s", char
                }
            }
        ' "$FILE_PATH")
        printf '{"status":"success","data":"%s"}' "$ESCAPED"
        ;;
    write)
        if [ -z "$content" ]; then
            printf '{"status":"error","message":"内容为空"}'
            exit 1
        fi
        TEMP_PATH="$FILE_PATH.tmp.$$"
        umask 077
        if printf "%s" "$content" > "$TEMP_PATH" && mv -f "$TEMP_PATH" "$FILE_PATH"; then
            printf '{"status":"success","message":"保存成功"}'
        else
            rm -f "$TEMP_PATH"
            printf '{"status":"error","message":"写入失败"}'
        fi
        ;;
    *)
        printf '{"status":"error","message":"未知操作"}'
        ;;
esac
