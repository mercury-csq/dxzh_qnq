/**
 * @file video_pipeline.h
 * @brief RTSP 解码、推理叠加、编码和媒体输出的处理管线。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef VIDEO_PIPELINE_H
#define VIDEO_PIPELINE_H

#include <cstdint>
#include <functional>
#include <memory>

class MessageHandler;

/** @brief 一次性抓拍请求快照，包含通道和预置位。 */
struct VideoPhotoRequest
{
    /// 标记当前是否有待处理的抓拍请求。
    bool pending;
    /// 请求抓拍对应的视频通道。
    uint8_t channel;
    /// 请求抓拍的拍照预置位编号（协议字段）。
    uint8_t preset;

    // 默认构造为空请求，避免管线启动时误触发抓拍。
    /**
     * @brief 默认构造为空请求，避免管线启动时误触发抓拍。
     */
    VideoPhotoRequest() : pending(false), channel(0), preset(0) {}
};

/** @brief 由主程序注入的视频业务回调，解耦管线和应用全局状态。 */
struct VideoPipelineHooks
{
    /// 返回主程序是否仍应继续处理视频帧。
    std::function<bool()> should_run;
    /// 获取抓拍时间间隔，控制周期性图片采集频率。
    std::function<int()> get_photo_interval_ms;
    /// 获取最近一次抓拍的时间戳，用于计算下一次抓拍是否到期。
    std::function<uint64_t()> get_last_photo_time_ms;
    /// 保存本次抓拍完成后的时间戳。
    std::function<void(uint64_t)> set_last_photo_time_ms;
    /// 获取外部提交的一次性抓拍请求。
    std::function<VideoPhotoRequest()> get_photo_request;
    /// 抓拍请求被处理后清除请求状态，避免同一请求重复执行。
    std::function<void()> clear_photo_request;
    /// 判断当前帧是否已经绘制雷达/AI 融合叠加结果。
    std::function<bool()> fusion_overlay_drawn_on_current_frame;
};

// 管理一条 RTSP 拉流、解码、AI 处理、编码和 RTP 推流链路。
// 对象由上层生命周期管理，而不是设计成进程级单例，使硬件资源能够随实例释放。
/** @brief 管理 RTSP 输入、MPP 解码、AI 处理和编码输出的非单例管线。 */
class VideoPipeline
{
public:
    // 创建视频管线，并注入消息处理器及抓拍/融合等业务回调。
    /**
     * @brief 创建视频管线，并注入消息处理器及抓拍/融合等业务回调。
     * @param message_handler 共享协议处理器，供查询状态、告警上报或照片上传使用。
     * @param hooks 视频处理业务回调集合，按值保存。
     */
    explicit VideoPipeline(MessageHandler &message_handler,
                           VideoPipelineHooks hooks = VideoPipelineHooks());
    // 停止视频和 RTP 相关后台资源后销毁管线。
    /**
     * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
     */
    ~VideoPipeline();

    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    VideoPipeline(const VideoPipeline &) = delete;
    /**
     * @brief 禁止复制或直接构造，避免重复拥有设备、线程或内存资源。
     */
    VideoPipeline &operator=(const VideoPipeline &) = delete;

    // 启动 RTSP 拉流和视频处理主循环；函数通常持续运行到 stop() 或输入流结束。
    /**
     * @brief 启动 RTSP 拉流和视频处理主循环；函数通常持续运行到 stop() 或输入流结束。
     * @param rtsp_url 设备服务或媒体地址，输入/输出方向以具体操作为准。
     * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
     * @note 该调用阻塞到停止或失败；退出路径回收本次 run 创建的队列、FFmpeg 和硬件资源。
     */
    int run(const char *rtsp_url);
    // 请求主循环停止，实际资源回收在处理流程退出时完成。
    /**
     * @brief 请求主循环停止，实际资源回收在处理流程退出时完成。
     */
    void stop();

    // 配置 RTP 传输模式、目的地址、目的端口和 SSRC 标识。
    /**
     * @brief 配置 RTP 传输模式、目的地址、目的端口和 SSRC 标识。
     * @param tcp_mode true 使用 TCP，false 使用 UDP。
     * @param dest_ip 目标 IPv4 地址，采用网络字节序。
     * @param dest_port UDP/TCP 端口号，采用主机字节序。
     * @param ssrc 媒体会话标识；传入整数按主机序表示，协议序列化时转为大端。
     * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
     */
    bool configureRtp(bool tcp_mode, uint32_t dest_ip, uint16_t dest_port, uint32_t ssrc);
    // 停止当前 RTP 会话并释放底层网络资源。
    /**
     * @brief 停止当前 RTP 会话并释放底层网络资源。
     */
    void stopRtp();
    // 返回视频主循环是否处于运行状态。
    /**
     * @brief 返回视频主循环是否处于运行状态。
     * @return 条件表达式 impl_ && impl_->running.load() 的布尔结果。
     */
    bool isRunning() const;

private:
    /// 隐藏 FFmpeg、MPP、队列和推理线程等实现细节，减少头文件依赖。
    struct Impl;
    /// 通过唯一指针管理实际实现对象，保证析构时自动释放资源。
    std::unique_ptr<Impl> impl_;
};

#endif
