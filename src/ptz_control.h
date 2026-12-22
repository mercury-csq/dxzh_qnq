/**
 * @file ptz_control.h
 * @brief 云台控制的本机 Unix domain socket 通道。
 * @details 只监听本机 socket 文件、不占用网络端口；网页 CGI（ptz.sh）把校验过的指令
 *          以一行 "k=v&k=v" 文本写入本通道，由主程序解析后交给注册的执行器。
 */

#ifndef PTZ_CONTROL_H
#define PTZ_CONTROL_H

#include <atomic>
#include <functional>
#include <string>
#include <pthread.h>

/** @brief 拥有 PTZ 本地控制 socket、监听线程和指令分发逻辑的单例。 */
class PtzControl
{
public:
    /**
     * @brief 指令执行回调。
     * @param action 动作名，通道已按白名单校验。
     * @param params 原始请求串，形如 "action=move&dir=up&speed=4"。
     * @return 一行响应，形如 "status=success&message=ok"；status 取 success/pending/error。
     */
    using CommandHandler = std::function<std::string(const std::string &action,
                                                     const std::string &params)>;

    /**
     * @brief 获取所属模块的进程内唯一实例。
     * @return 进程内唯一实例的引用；调用者不负责 delete。
     */
    static PtzControl &getInstance();

    /**
     * @brief 默认 socket 路径。
     * @return 静态字符串常量，调用者不负责释放。
     */
    static const char *defaultSocketPath();

    /**
     * @brief 创建并监听本地 socket，启动单线程串行处理循环。
     * @param socket_path 为 nullptr 时使用 defaultSocketPath()。
     * @return 成功建立监听并启动线程时返回 true。
     */
    bool start(const char *socket_path = nullptr);

    /**
     * @brief 停止监听线程、关闭 socket 并删除 socket 文件。
     */
    void stop();

    /**
     * @brief 返回监听线程是否处于运行状态。
     * @return 正在监听时返回 true。
     */
    bool isRunning() const { return running_.load(); }

    /**
     * @brief 注册实际执行器；未注册时通道统一返回 pending，表示通道已通、底层控制待接入。
     * @param handler 指令执行回调。
     */
    void setCommandHandler(CommandHandler handler);

    PtzControl(const PtzControl &) = delete;
    PtzControl &operator=(const PtzControl &) = delete;

private:
    PtzControl();
    ~PtzControl();

    /**
     * @brief 线程入口，转调 serve()。
     * @param arg PtzControl 实例指针。
     * @return 固定返回 nullptr。
     */
    static void *threadEntry(void *arg);

    /**
     * @brief 循环 accept 连接、读取一行指令、写回一行响应。
     */
    void serve();

    /**
     * @brief 校验动作白名单并交给执行器。
     * @param request 原始请求串，不含换行。
     * @return 一行响应，不含换行。
     */
    std::string handleRequest(const std::string &request) const;

    /** @brief 监听 socket 描述符，-1 表示未创建。 */
    int listen_fd_;
    /** @brief 监听线程运行标志。 */
    std::atomic<bool> running_;
    /** @brief 监听线程是否已创建，用于 stop() 中决定是否 join。 */
    bool thread_started_;
    /** @brief 监听线程句柄。 */
    pthread_t thread_;
    /** @brief 当前使用的 socket 文件路径。 */
    std::string socket_path_;
    /** @brief 实际指令执行器。 */
    CommandHandler handler_;
};

#endif // PTZ_CONTROL_H
