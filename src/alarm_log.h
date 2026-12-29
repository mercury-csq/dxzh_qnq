/**
 * @file alarm_log.h
 * @brief 报警日志：把每次触发的报警以「时间|事件|详情」追加到独立文件，供网页日志页表格展示。
 * @details 与运行日志分开存放，避免报警记录被 1000 行的滚动截断冲掉；
 *          文件超过 1MB 时轮转为 alarm.log.1，只保留一代。
 */

#ifndef ALARM_LOG_H
#define ALARM_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 设置报警日志路径，不调用时使用 /opt/sample/svp/log/alarm.log。
 * @param path 目标文件路径，为 NULL 或空串时忽略。
 */
void alarm_log_init(const char *path);

/**
 * @brief 追加一条报警记录。
 * @param event 事件名，例如「AI报警」。
 * @param detail 详情文本，不允许包含换行与竖线。
 * @return 0 成功，-1 打开文件失败。
 */
int alarm_log_append(const char *event, const char *detail);

#ifdef __cplusplus
}
#endif

#endif // ALARM_LOG_H
