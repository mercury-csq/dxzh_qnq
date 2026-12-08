/**
 * @file gpio_control.cpp
 * @brief Linux sysfs GPIO 输出与跨线程状态缓存。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "gpio_control.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <unistd.h>

namespace
{
/** @brief 某个 GPIO 的初始化、不可用和当前业务输出状态缓存。 */
struct GpioOutputState
{
    bool initialized;
    bool unavailable;
    bool current_state;
    /**
     * @brief 创建尚未初始化且未判定为不可用的 GPIO 缓存项。
     */
    GpioOutputState() : initialized(false), unavailable(false), current_state(false) {}
};

std::mutex g_gpio_mutex;
std::map<int, GpioOutputState> g_gpio_states;

}

// 通过 Linux GPIO sysfs 设置输出状态。
// enabled 表示业务上的开关状态，active_high 用于适配继电器或指示灯的有效电平逻辑。
// 函数同时缓存已成功设置的状态，避免每帧或每次重复业务调用都访问 sysfs。
/*
 * @brief GPIO 必须已由自启脚本导出并配置为输出；程序仅按有效电平写入开关状态。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool gpio_set_output(int gpio, bool enabled, bool active_high, const char *name)
{
    if (gpio < 0 || !name)
        return false;

    // GPIO 状态表和实际写操作共用同一把锁，防止多个线程同时操作同一个 GPIO。
    std::lock_guard<std::mutex> lock(g_gpio_mutex);
    GpioOutputState &state = g_gpio_states[gpio];
    // 一旦确认 GPIO 不可用，本次进程内不再反复打印错误和访问失败路径。
    if (state.unavailable)
        return false;
    // 状态没有变化时直接返回，减少 open/write/close 系统调用。
    if (state.initialized && state.current_state == enabled)
        return true;

    // 将业务状态转换为实际电平：active-high 输出 enabled，active-low 输出相反电平。
    const bool high = enabled ? active_high : !active_high;
    const char value = high ? '1' : '0';
    // sysfs GPIO value 节点接收单字符 '0'/'1'，写入后立即关闭文件描述符。
    const std::string value_path = std::string("/sys/class/gpio/gpio") +
                                   std::to_string(gpio) + "/value";
    const int fd = open(value_path.c_str(), O_WRONLY | O_CLOEXEC);
    const ssize_t written = fd >= 0 ? write(fd, &value, 1) : -1;
    if (written != 1)
    {
        // 写入失败通常表示 GPIO 尚未 export、方向不是 output 或底层节点不存在；
        // 标记 unavailable，避免后续高频调用持续触发相同错误。
        const int saved_errno = errno != 0 ? errno : EIO;
        if (fd >= 0)
            close(fd);
        std::fprintf(stderr,
                     "[%s] cannot write GPIO%d value (configure export/direction in startup): %s\n",
                     name, gpio, std::strerror(saved_errno));
        state.unavailable = true;
        return false;
    }
    close(fd);

    // 只有完整写入成功后才更新缓存状态，确保缓存不会掩盖实际硬件写失败。
    state.initialized = true;
    state.current_state = enabled;
    std::fprintf(stderr, "[%s] GPIO%d=%d (%s)\n", name, gpio, high ? 1 : 0,
                 enabled ? "on" : "off");
    return true;
}
