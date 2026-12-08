/**
 * @file gpio_control.h
 * @brief Linux sysfs GPIO 输出与跨线程状态缓存。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef ONVIF_GPIO_CONTROL_H
#define ONVIF_GPIO_CONTROL_H

// GPIO 必须已由自启脚本导出并配置为输出；程序仅按有效电平写入开关状态。
/**
 * @brief GPIO 必须已由自启脚本导出并配置为输出；程序仅按有效电平写入开关状态。
 * @param gpio Linux GPIO 编号；负值的支持情况取决于对应设备接口。
 * @param enabled 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param active_high 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 * @param name 对象名称或网络接口名；调用方保证字符串有效。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool gpio_set_output(int gpio, bool enabled, bool active_high, const char *name);

#endif
