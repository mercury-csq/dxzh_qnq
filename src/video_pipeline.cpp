/**
 * @file video_pipeline.cpp
 * @brief RTSP 解码、推理叠加、编码和媒体输出的处理管线。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "video_pipeline_internal.h"

#include "message_handler.h"
#include "photo_manager.h"
#include "hls_writer.h"
#include "flv_stream.h"

#include <cstring>
#include <cstdio>
#include <mutex>
#include <cstdlib>
#include <utility>
#include <chrono>
#include <algorithm>
#include <unistd.h>

namespace
{
const int VIDEO_PIPELINE_MAX_URL = 512;
const unsigned int AI_INFERENCE_FRAME_STRIDE = 2U;

/**
 * @brief 使用单调时钟统计视频各阶段耗时，不受协议校时影响。
 * @return 单调时间，单位为微秒。
 */
uint64_t pipeline_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 通过 MessageHandler 查询当前是否允许视频传输，作为 RTP 入队前的业务开关。
/**
 * @brief 通过 MessageHandler 查询当前是否允许视频传输，作为 RTP 入队前的业务开关。
 * @param opaque 回调上下文指针；不转移对象所有权。
 * @return 条件表达式 opaque && static_cast<MessageHandler *>(opaque)->isVideoTransmitting() 的布尔结果。
 */
bool is_video_transmitting(void *opaque)
{
    return opaque && static_cast<MessageHandler *>(opaque)->isVideoTransmitting();
}

// 将 RTP 网络错误转交给业务层，由 MessageHandler 统一记录和上报。
/**
 * @brief 将 RTP 网络错误转交给业务层，由 MessageHandler 统一记录和上报。
 * @param opaque 回调上下文指针；不转移对象所有权。
 */
void report_video_network_error(void *opaque)
{
    if (opaque)
        static_cast<MessageHandler *>(opaque)->reportVideoNetworkError();
}
}

/** @brief 管线独占的 FFmpeg、MPP 队列、推理线程与停止状态。 */
struct VideoPipeline::Impl
{
    // 保存一次视频任务所需的 FFmpeg、MPP、RTSP 队列和推理线程状态。
    /**
     * @brief 保存一次视频任务所需的 FFmpeg、MPP、RTSP 队列和推理线程状态。
     * @param handler 业务回调；调用时机与生命周期见接口说明。
     * @param pipeline_hooks 视频处理业务回调集合，按值保存。
     */
    explicit Impl(MessageHandler &handler, VideoPipelineHooks pipeline_hooks)
        : message_handler(handler), packet_queue(), packet_queue_started(0),
          fmt_ctx(NULL), codecpar(NULL), dec_ctx(NULL), parser_ctx(NULL),
          dec_frame(NULL), video_stream_index(-1), infer_worker(),
          network_initialized(0), stop_requested(false), running(false),
          hooks(std::move(pipeline_hooks))
    {
    }

    /** @brief 借用的控制协议处理器，生命周期由主程序保证。 */
    MessageHandler &message_handler;
    /** @brief 本次视频任务的 RTSP 压缩包队列。 */
    RtspPacketQueue packet_queue;
    /** @brief 拉包线程是否已启动并需要停止。 */
    int packet_queue_started;
    /** @brief 借用或持有的 FFmpeg 解复用上下文，所有权由外层管线管理。 */
    AVFormatContext *fmt_ctx;
    /** @brief 输入视频流参数，借用自 AVFormatContext。 */
    AVCodecParameters *codecpar;
    /** @brief FFmpeg parser 使用的解码上下文。 */
    AVCodecContext *dec_ctx;
    /** @brief 按访问单元拆分输入码流的 FFmpeg parser。 */
    AVCodecParserContext *parser_ctx;
    /** @brief 承载 MPP 映射图像的 AVFrame。 */
    AVFrame *dec_frame;
    /** @brief 选中的输入视频流索引。 */
    int video_stream_index;
    /** @brief 异步 YOLO 推理线程及其双缓冲状态。 */
    YoloV8InferWorker infer_worker;
    /** @brief FFmpeg 网络功能是否初始化成功。 */
    int network_initialized;
    /** @brief 管线停止请求，供 FFmpeg 中断或工作循环检测。 */
    std::atomic<bool> stop_requested;
    /** @brief 视频管线是否已经进入 run 主循环。 */
    std::atomic<bool> running;
    /** @brief 串行化视频 RTP 配置与停止操作。 */
    std::mutex rtp_control_mutex;
    /** @brief 主程序注入的抓拍和运行状态回调。 */
    VideoPipelineHooks hooks;
};

/*
 * @brief 创建视频管线，并注入消息处理器及抓拍等业务回调。
 */
VideoPipeline::VideoPipeline(MessageHandler &message_handler, VideoPipelineHooks hooks)
    : impl_(new Impl(message_handler, std::move(hooks)))
{
    // 注册 RTP 活跃状态和网络错误回调，使 RTP 发送线程能够查询业务状态并上报异常。
    video_rtp_set_callbacks(&message_handler, is_video_transmitting,
                            report_video_network_error);
}

/*
 * @brief 销毁对象并执行其实现规定的停止、关闭和资源回收流程。
 */
VideoPipeline::~VideoPipeline()
{
    // 析构时先停止主处理流程，再停止 RTP，最后解除回调，避免后台线程继续访问已销毁对象。
    stop();
    stopRtp();
    video_rtp_set_callbacks(NULL, NULL, NULL);
}

/*
 * @brief 请求主循环停止，实际资源回收在处理流程退出时完成。
 */
void VideoPipeline::stop()
{
    // 只设置停止标志；正在阻塞的 RTSP 队列会通过 stop_requested 和条件变量自行退出。
    if (impl_)
        impl_->stop_requested.store(true);
}

/*
 * @brief 配置 RTP 传输模式、目的地址、目的端口和 SSRC 标识。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool VideoPipeline::configureRtp(bool tcp_mode, uint32_t dest_ip, uint16_t dest_port, uint32_t ssrc)
{
    // 在互斥锁保护下切换 RTP 会话，避免配置线程和发送线程同时操作 socket。
    if (!impl_)
        return false;
    std::lock_guard<std::mutex> lock(impl_->rtp_control_mutex);
    video_rtp_configure(tcp_mode, dest_ip, dest_port, ssrc);
    return true;
}

/*
 * @brief 停止当前 RTP 会话并释放底层网络资源。
 */
void VideoPipeline::stopRtp()
{
    // 停止当前 RTP 会话并关闭底层 TCP/UDP 资源。
    if (!impl_)
        return;
    std::lock_guard<std::mutex> lock(impl_->rtp_control_mutex);
    video_rtp_stop();
}

/*
 * @brief 返回视频主循环是否处于运行状态。
 * @return 条件表达式 impl_ && impl_->running.load() 的布尔结果。
 */
bool VideoPipeline::isRunning() const
{
    // 返回视频主循环是否已经进入运行状态。
    return impl_ && impl_->running.load();
}

/*
 * @brief 启动 RTSP 拉流和视频处理主循环；函数通常持续运行到 stop() 或输入流结束。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 * @note 该调用阻塞到停止或失败；退出路径回收本次 run 创建的队列、FFmpeg 和硬件资源。
 */
int VideoPipeline::run(const char *rtsp_url)
{
    // 视频处理主入口：RTSP 拉流 -> FFmpeg parser -> MPP 解码/VPSS -> AI 与业务叠加 -> VENC/RTP 输出。
    // 函数结束时统一按相反顺序释放线程、帧、解析器、解码器和 FFmpeg 网络资源。
    printf("VideoPipeline::run: enter\n");
    Impl &state = *impl_;
    MessageHandler &msg_handler = state.message_handler;
    state.stop_requested.store(false);
    if (state.running.exchange(true))
    {
        fprintf(stderr, "[relay] video pipeline is already running\n");
        return -1;
    }

    if (!rtsp_url || rtsp_url[0] == '\0')
    {
        fprintf(stderr, "[relay] RTSP input URL is empty\n");
        state.running.store(false);
        return -1;
    }

    AVFormatContext *&fmt_ctx = state.fmt_ctx;
    AVCodecParameters *&codecpar = state.codecpar;
    AVCodecContext *&dec_ctx = state.dec_ctx;
    AVCodecParserContext *&parser_ctx = state.parser_ctx;
    AVFrame *&dec_frame = state.dec_frame;
    int &video_stream_index = state.video_stream_index;
    RtspPacketQueue &packet_queue = state.packet_queue;
    int &packet_queue_started = state.packet_queue_started;
    YoloV8InferWorker &infer_worker = state.infer_worker;
    int ret = -1;
    int &network_initialized = state.network_initialized;

    fmt_ctx = NULL;
    codecpar = NULL;
    dec_ctx = NULL;
    parser_ctx = NULL;
    dec_frame = NULL;
    video_stream_index = -1;
    packet_queue_started = 0;
    network_initialized = 0;
    memset(&infer_worker, 0, sizeof(infer_worker));
    packet_queue.stop_requested = &state.stop_requested;

    int decode_only = 0;
    int output_fps = 0;
    const int hw_decoder = 1;
    int frame_count = 0;
    int push_fail_count = 0;
    uint64_t next_inference_ms = 0;
    uint64_t inference_frame_sequence = 0;
    uint64_t stats_start_us = pipeline_us();
    uint64_t stats_frames = 0, decode_us = 0, business_us = 0, encode_us = 0;
    uint64_t decode_max = 0, business_max = 0, encode_max = 0;

    if (output_fps < 0)
        output_fps = 0;
    if (output_fps > 60)
        output_fps = 60;

    if (avformat_network_init() < 0)
    {
        fprintf(stderr, "Cannot initialize FFmpeg network support\n");
        state.running.store(false);
        return -1;
    }
    network_initialized = 1;

    // 先把业务配置中的认证信息写入临时 URL，再交给 FFmpeg 建立 RTSP 会话，避免修改调用方字符串。
    char rtsp_with_auth[VIDEO_PIPELINE_MAX_URL * 2] = {0};
    if (apply_rtsp_credentials(rtsp_url, rtsp_with_auth, sizeof(rtsp_with_auth)) == 0 &&
        rtsp_with_auth[0] != '\0')
        rtsp_url = rtsp_with_auth;

    if (rtsp_pull_stream(rtsp_url, &fmt_ctx, &video_stream_index, &codecpar, &packet_queue) != 0)
        goto end;
    packet_queue_started = 1;

    // 根据 RTSP 探测到的 codecpar 创建 FFmpeg 解码上下文和 parser；parser 负责把网络 packet 拆成完整 AU。
    dec_ctx = avcodec_alloc_context3(NULL);
    if (!dec_ctx)
    {
        fprintf(stderr, "Cannot allocate parser context\n");
        goto end;
    }
    if (avcodec_parameters_to_context(dec_ctx, codecpar) < 0)
    {
        fprintf(stderr, "Cannot copy codec params to parser\n");
        goto end;
    }
    parser_ctx = av_parser_init(codecpar->codec_id);
    if (!parser_ctx)
    {
        fprintf(stderr, "Cannot initialize parser\n");
        goto end;
    }

    if (video_pipeline_initialize_hardware(
            dec_ctx->width, dec_ctx->height, hw_decoder, codecpar->codec_id,
            fmt_ctx->streams[video_stream_index]->avg_frame_rate,
            decode_only, &output_fps) != 0)
        goto end;

    fprintf(stderr, "[video] input=%dx%d codec=%s source_fps=%.2f encoder_fps=%u optimized=O2\n",
            dec_ctx->width, dec_ctx->height, avcodec_get_name(codecpar->codec_id),
            av_q2d(fmt_ctx->streams[video_stream_index]->avg_frame_rate), yolov8_get_rc_fps());

    // HLS 输出与视频管线同生命周期：分片写入 /tmp/hls（由 hls_writer 内部 mkdir），
    // 由 lighttpd 以静态文件方式托管给网页预览。
    (void)hls_writer_start("/tmp/hls");
    // 低延迟通道：独立端口提供 HTTP-FLV，前端用 mpegts.js 直接播放。
    (void)flv_stream_start(8080);

    // AVFrame 作为 MPP/推理/编码之间的当前帧容器；实际像素由 VPSS mmap 后临时借用。
    dec_frame = av_frame_alloc();
    if (!dec_frame)
    {
        fprintf(stderr, "Cannot allocate decode frame\n");
        goto end;
    }

    if (!decode_only && yolov8_infer_worker_start(&infer_worker, dec_ctx->width, dec_ctx->height) != 0)
    {
        fprintf(stderr, "Cannot start inference worker\n");
        goto end;
    }

    printf("Starting pull loop...\n");
    while ((!state.hooks.should_run || state.hooks.should_run()) &&
           !state.stop_requested.load())
    {
        // 每轮先执行业务定时任务，再从解码链取一帧；没有可显示帧时短暂让出 CPU，避免忙等。
        msg_handler.tick();

        int reset_decoder = 0;
        ot_video_frame_info mpp_frame_info;
        memset(&mpp_frame_info, 0, sizeof(mpp_frame_info));

        const uint64_t decode_start = pipeline_us();
        int decode_ret = mpp_decode_frame(&packet_queue, parser_ctx, dec_ctx, dec_frame,
                                          &mpp_frame_info, &reset_decoder);
        const uint64_t decode_elapsed = pipeline_us() - decode_start;
        decode_us += decode_elapsed;
        decode_max = std::max(decode_max, decode_elapsed);
        if (decode_ret < 0)
        {
            fprintf(stderr, "Decoder stopped or error\n");
            break;
        }
        if (decode_ret == 0)
        {
            usleep(1000);
            continue;
        }

        const uint64_t business_start = pipeline_us();
        if (!decode_only)
        {
            // AI 不必处理每一帧，按固定步长抽帧；检测结果随后绘制到当前输出帧并参与抓拍/告警。
            ++inference_frame_sequence;
            if (inference_frame_sequence % AI_INFERENCE_FRAME_STRIDE == 0)
                yolov8_infer_frame(dec_frame, &infer_worker, 0, &next_inference_ms);
            yolov8_draw_cached_rects(dec_frame);
            draw_device_status_watermark(dec_frame, msg_handler);
            handle_ai_detection_capture(dec_frame, msg_handler);
            if (!state.hooks.fusion_overlay_drawn_on_current_frame ||
                !state.hooks.fusion_overlay_drawn_on_current_frame())
                draw_fusion_overlay_results(dec_frame);

            const int photo_interval_ms = state.hooks.get_photo_interval_ms ?
                                              state.hooks.get_photo_interval_ms() : 0;
            const uint64_t last_photo_time_ms = state.hooks.get_last_photo_time_ms ?
                                                    state.hooks.get_last_photo_time_ms() : 0;
            if (photo_interval_ms > 0 &&
                (now_ms() - last_photo_time_ms) >= (uint64_t)photo_interval_ms)
            {
                // 周期抓拍直接使用当前已完成叠加的帧，并通过 hook 更新下一次抓拍时间。
                PhotoManager::instance().capture(dec_frame, true);
                if (state.hooks.set_last_photo_time_ms)
                    state.hooks.set_last_photo_time_ms(now_ms());
            }

            const VideoPhotoRequest photo_request = state.hooks.get_photo_request ?
                                                         state.hooks.get_photo_request() :
                                                         VideoPhotoRequest();
            if (photo_request.pending)
            {
                // 直接抓拍当前帧并启动文件传输，preset 仅作为拍照标识随请求传递。
                if (PhotoManager::instance().capture(dec_frame, true) == 0)
                {
                    PhotoItem item;
                    if (PhotoManager::instance().pop_photo(item))
                    {
                        msg_handler.start_photo_transfer(item.data, item.size,
                                                         photo_request.channel,
                                                         photo_request.preset);
                        free(item.data);
                    }
                }
                if (state.hooks.clear_photo_request)
                    state.hooks.clear_photo_request();
            }
        }
        else
        {
            draw_device_status_watermark(dec_frame, msg_handler);
        }

        const uint64_t encode_start = pipeline_us();
        const uint64_t business_elapsed = encode_start - business_start;
        business_us += business_elapsed;
        business_max = std::max(business_max, business_elapsed);
        // VENC must consume the CPU OSD/AI overlays written into dec_frame so the
        // local preview and master RTP output contain the same annotations.
        int push_ret = yolov8_encode_and_push_frame(dec_frame);
        const uint64_t encode_elapsed = pipeline_us() - encode_start;
        encode_us += encode_elapsed;
        encode_max = std::max(encode_max, encode_elapsed);
        if (push_ret != 0)
        {
            ++push_fail_count;
            if (push_fail_count <= 5 || (push_fail_count % 100) == 0)
                fprintf(stderr, "VENC push failed ret=%#x\n", push_ret);
        }
        mpp_decoder_release_frame(&mpp_frame_info, dec_frame);
        // 编码器提交和推流处理完成后，解除本帧 mmap 并将 VPSS buffer 归还，不能跨循环继续使用。
        ++stats_frames;
        const uint64_t stats_now = pipeline_us();
        if (stats_now - stats_start_us >= 5000000)
        {
            pthread_mutex_lock(&packet_queue.mutex);
            const size_t queue_depth = packet_queue.packets.size();
            const uint64_t dropped = packet_queue.dropped_packets;
            pthread_mutex_unlock(&packet_queue.mutex);
            fprintf(stderr, "[video] fps=%.1f frames=%llu stage_ms{decode=%.1f business=%.1f encode=%.1f} "
                    "max_ms{%llu,%llu,%llu} rtsp_queue=%zu rtsp_dropped=%llu venc_pending=%u errors=%d\n",
                    stats_frames * 1000000.0 / (stats_now - stats_start_us),
                    (unsigned long long)stats_frames, decode_us / (stats_frames * 1000.0),
                    business_us / (stats_frames * 1000.0), encode_us / (stats_frames * 1000.0),
                    (unsigned long long)(decode_max / 1000), (unsigned long long)(business_max / 1000),
                    (unsigned long long)(encode_max / 1000), queue_depth, (unsigned long long)dropped,
                    g_yolov8_ctx.pending_vb_count, push_fail_count);
            stats_start_us = stats_now;
            stats_frames = decode_us = business_us = encode_us = 0;
            decode_max = business_max = encode_max = 0;
        }

        if (++frame_count % 1000 == 0)
            printf("Pushed %d frames\n", frame_count);
    }

    ret = 0;

end:
    // 清理顺序：先停 RTSP 生产线程，再停推理线程和 MPP 硬件，最后释放 FFmpeg parser/context。
    if (packet_queue_started)
    {
        rtsp_packet_queue_stop(&packet_queue);
        packet_queue_started = 0;
    }
    yolov8_infer_worker_stop(&infer_worker);
    hls_writer_stop();
    flv_stream_stop();
    video_pipeline_cleanup_hardware();

    if (parser_ctx)
        av_parser_close(parser_ctx);
    if (dec_frame)
        av_frame_free(&dec_frame);
    if (dec_ctx)
        avcodec_free_context(&dec_ctx);
    if (fmt_ctx)
        avformat_close_input(&fmt_ctx);
    if (network_initialized)
        avformat_network_deinit();

    state.running.store(false);
    return ret;
}
