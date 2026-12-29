/**
 * @file alarm_log.cpp
 * @brief 报警日志写入实现。
 */

#include "alarm_log.h"

#include <sys/stat.h>
#include <ctime>
#include <cstdio>
#include <mutex>
#include <string>

namespace
{
/** @brief 默认报警日志路径，与运行日志同目录。 */
const char *kDefaultAlarmLog = "/opt/sample/svp/log/alarm.log";
/** @brief 单文件上限，超过后轮转为 .1。 */
const long kMaxAlarmLogBytes = 1024 * 1024;

std::mutex g_alarm_log_mutex;
std::string g_alarm_log_path = kDefaultAlarmLog;

/** @brief 文件过大时轮转一次；调用前必须已持锁。 */
void rotate_if_needed_locked()
{
    struct stat st;
    if (stat(g_alarm_log_path.c_str(), &st) != 0 || st.st_size < kMaxAlarmLogBytes)
        return;
    const std::string backup = g_alarm_log_path + ".1";
    remove(backup.c_str());
    if (rename(g_alarm_log_path.c_str(), backup.c_str()) != 0)
        remove(g_alarm_log_path.c_str());
}

} // namespace

void alarm_log_init(const char *path)
{
    if (!path || !path[0])
        return;
    std::lock_guard<std::mutex> lock(g_alarm_log_mutex);
    g_alarm_log_path = path;
}

int alarm_log_append(const char *event, const char *detail)
{
    if (!event || !event[0])
        return -1;

    std::lock_guard<std::mutex> lock(g_alarm_log_mutex);
    rotate_if_needed_locked();

    FILE *fp = fopen(g_alarm_log_path.c_str(), "a");
    if (!fp)
        return -1;

    const time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char stamp[24];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm_now);

    fprintf(fp, "%s|%s|%s\n", stamp, event, detail ? detail : "");
    fclose(fp);
    return 0;
}
