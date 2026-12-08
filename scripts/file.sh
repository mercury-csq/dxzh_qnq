#!/bin/sh

# ============================================================
# file.sh - 文件操作 CGI
# 支持: list, view, edit, save, upload, download
# 只对 .txt .conf .log .sh .json .xml .html .css .js .md 等文本文件允许查看/编辑
# ============================================================

# ---- 读取所有输入 ----
request_data=${QUERY_STRING:-}
if [ "${REQUEST_METHOD:-POST}" = "POST" ]; then
    post_data=$(cat)
    [ -n "$post_data" ] && request_data=$post_data
fi

# ---- 参数解析 ----
action=$(echo "$request_data" | sed -n 's/.*action=\([^&]*\).*/\1/p')
path=$(echo "$request_data" | sed -n 's/.*path=\([^&]*\).*/\1/p')
filename=$(echo "$request_data" | sed -n 's/.*filename=\([^&]*\).*/\1/p')
content=$(echo "$request_data" | sed -n 's/.*content=\([^&]*\).*/\1/p')
is_base64=$(echo "$request_data" | sed -n 's/.*is_base64=\([^&]*\).*/\1/p')

# ---- URL 解码 ----
urldecode() {
    echo "$1" | sed 's/+/ /g; s/%2B/+/g; s/%2F/\//g; s/%3D/=/g; s/%20/ /g'
}
path=$(urldecode "$path")
filename=$(urldecode "$filename")
content=$(urldecode "$content")
is_base64=$(urldecode "$is_base64")

[ -z "$path" ] && path="/data/onvif_photos"
[ "$path" != "/" ] && path=$(echo "$path" | sed 's:/*$::')

# ========== 下载分支 ==========
if [ "$action" = "download" ]; then
    if [ ! -f "$path" ]; then
        echo "Status: 404 Not Found"
        echo "Content-Type: text/plain"
        echo
        echo "File not found"
        exit 1
    fi
    mime_type="application/octet-stream"
    case "$path" in
        *.jpg|*.jpeg) mime_type="image/jpeg" ;;
        *.png)        mime_type="image/png" ;;
        *.gif)        mime_type="image/gif" ;;
        *.bmp)        mime_type="image/bmp" ;;
        *.webp)       mime_type="image/webp" ;;
        *.ico)        mime_type="image/x-icon" ;;
        *.ppm)        mime_type="image/x-portable-pixmap" ;;
        *.txt)        mime_type="text/plain" ;;
        *.html|*.htm) mime_type="text/html" ;;
        *.css)        mime_type="text/css" ;;
        *.js)         mime_type="application/javascript" ;;
        *.json)       mime_type="application/json" ;;
        *.pdf)        mime_type="application/pdf" ;;
        *.zip)        mime_type="application/zip" ;;
        *.gz)         mime_type="application/gzip" ;;
        *.tar)        mime_type="application/x-tar" ;;
        *.sh)         mime_type="text/x-shellscript" ;;
        *.conf|*.cfg) mime_type="text/plain" ;;
    esac
    filename=$(basename "$path")
    echo "Content-Type: $mime_type"
    echo "Content-Disposition: attachment; filename=\"$filename\""
    echo "Content-Length: $(stat -c %s "$path" 2>/dev/null || stat -f %z "$path" 2>/dev/null)"
    echo
    cat "$path"
    exit 0
fi

# ========== 其他操作 JSON ==========
echo "Content-Type: application/json"
echo

# ---- 定义允许查看/编辑的文本扩展名 ----
is_text_file() {
    case "$1" in
        *.txt|*.log|*.conf|*.cfg|*.sh|*.bash|*.html|*.htm|*.css|*.js|*.json|*.xml|*.yaml|*.yml|*.md|*.ini|*.env|*.py|*.c|*.cpp|*.h|*.go|*.rs|*.java)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

case "$action" in
    list)
        if [ -d "$path" ]; then
            cd "$path" 2>/dev/null || { echo '{"status":"error","message":"无法进入目录"}'; exit 1; }
            entries=""
            for item in *; do
                [ -e "$item" ] || continue
                type="file"
                [ -d "$item" ] && type="dir"
                item_esc=$(echo "$item" | sed 's/"/\\"/g')
                entries="${entries}{\"name\":\"$item_esc\",\"type\":\"$type\"},"
            done
            entries=${entries%,}
            echo "{\"status\":\"success\",\"data\":[$entries]}"
        else
            echo "{\"status\":\"error\",\"message\":\"目录不存在: $path\"}"
        fi
        ;;
    view|edit)
        if [ ! -f "$path" ]; then
            echo "{\"status\":\"error\",\"message\":\"文件不存在: $path\"}"
            exit 1
        fi
        if [ ! -r "$path" ]; then
            echo "{\"status\":\"error\",\"message\":\"文件不可读: $path\"}"
            exit 1
        fi
        file_size=$(stat -c %s "$path" 2>/dev/null || stat -f %z "$path" 2>/dev/null)
        # ---- 图片文件：支持预览 ----
        case "$path" in
            *.jpg|*.jpeg|*.png|*.gif|*.bmp|*.webp|*.ico|*.ppm)
                if [ "$action" = "edit" ]; then
                    echo "{\"status\":\"error\",\"message\":\"图片文件不支持在线编辑\"}"
                    exit 1
                fi
                mime_type=""
                case "$path" in
                    *.jpg|*.jpeg) mime_type="image/jpeg" ;;
                    *.png)        mime_type="image/png" ;;
                    *.gif)        mime_type="image/gif" ;;
                    *.bmp)        mime_type="image/bmp" ;;
                    *.webp)       mime_type="image/webp" ;;
                    *.ico)        mime_type="image/x-icon" ;;
                    *.ppm)        mime_type="image/x-portable-pixmap" ;;
                esac
                encoded=$(base64 "$path" | tr -d '\n\r' | sed 's/[[:space:]]//g')
                if [ "${path##*.}" = "ppm" ]; then
                    echo "{\"status\":\"success\",\"type\":\"ppm\",\"mime\":\"$mime_type\",\"data\":\"$encoded\"}"
                else
                    echo "{\"status\":\"success\",\"type\":\"image\",\"mime\":\"$mime_type\",\"data\":\"$encoded\"}"
                fi
                ;;
            *)
                # ---- 非图片文件：只允许文本 ----
                if is_text_file "$path"; then
                    if [ "$action" = "edit" ] && [ "$file_size" -gt 1048576 ]; then
                        echo "{\"status\":\"error\",\"message\":\"文件过大（>1MB），编辑可能超时\"}"
                        exit 1
                    fi
                    # 转义双引号，每行末尾加 \n
                    content=$(cat "$path" | sed 's/"/\\"/g' | awk '{printf "%s\\n", $0}')
                    echo "{\"status\":\"success\",\"type\":\"text\",\"data\":\"$content\"}"
                else
                    # 非文本文件：拒绝查看
                    echo "{\"status\":\"error\",\"message\":\"该文件为二进制或非文本类型，无法在线查看，请使用下载功能\"}"
                fi
                ;;
        esac
        ;;
    save)
        if [ -z "$content" ]; then
            echo "{\"status\":\"error\",\"message\":\"内容为空\"}"
            exit 1
        fi
        if [ ! -f "$path" ]; then
            echo "{\"status\":\"error\",\"message\":\"文件不存在，无法保存\"}"
            exit 1
        fi
        # 只有文本文件才允许保存（防止二进制数据被破坏）
        if ! is_text_file "$path"; then
            echo "{\"status\":\"error\",\"message\":\"非文本文件不允许在线保存\"}"
            exit 1
        fi
        cp "$path" "${path}.bak" 2>/dev/null
        echo "$content" > "$path"
        if [ $? -eq 0 ]; then
            echo "{\"status\":\"success\",\"message\":\"文件已保存\"}"
        else
            echo "{\"status\":\"error\",\"message\":\"保存失败（权限不足或文件系统只读）\"}"
        fi
        ;;
    upload)
        if [ -z "$content" ] || [ -z "$filename" ]; then
            echo "{\"status\":\"error\",\"message\":\"缺少文件内容或文件名\"}"
            exit 1
        fi
        if [ -d "$path" ]; then
            TARGET="${path}/${filename}"
        else
            TARGET="$path"
        fi
        if [ "$is_base64" = "1" ]; then
            echo "$content" | base64 -d > "$TARGET"
        else
            echo "$content" > "$TARGET"
        fi
        if [ $? -eq 0 ]; then
            echo "{\"status\":\"success\",\"message\":\"文件已上传至 $TARGET\"}"
        else
            echo "{\"status\":\"error\",\"message\":\"上传失败（权限不足或磁盘满）\"}"
        fi
        ;;
    *)
        echo "{\"status\":\"error\",\"message\":\"未知操作: $action\"}"
        ;;
esac
