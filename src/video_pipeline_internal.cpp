/**
 * @file video_pipeline_internal.cpp
 * @brief RTSP 包队列、MPP 解码、NPU 工作线程与 VENC 内部资源管理。
 * @details 实现接口的边界校验、状态转换与失败清理；函数体注释说明关键处理阶段。
 */

#include "video_pipeline_internal.h"

#include "securec.h"
#include "hls_writer.h"
#include "flv_stream.h"
#include "record_writer.h"

#include <cerrno>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <chrono>
#include <new>
#include <unistd.h>

/** @brief 进程信号处理与主循环共享的运行标志。 */
extern volatile sig_atomic_t g_running;

/** @brief 进程内 MPP VDEC/VPSS 解码链路上下文。 */
MppDecodeCtx g_mpp_decode_ctx = {};
/** @brief YOLO 模型、后处理与 VENC 共享上下文。 */
YoloV8InferCtx g_yolov8_ctx = {};
/** @brief 编码输出和 RTP 队列的当前统计窗口。 */
H264RuntimeStats g_h264_stats = {};
/** @brief 保护 H.264/H.265 参数集缓存的互斥量。 */
std::mutex g_h264_parameter_set_mutex;
/** @brief 带 Annex B 起始码的 H.264 SPS 缓存。 */
std::vector<uint8_t> g_h264_sps_annexb;
/** @brief 带 Annex B 起始码的 H.264 PPS 缓存。 */
std::vector<uint8_t> g_h264_pps_annexb;
/** @brief 带 Annex B 起始码的 H.265 VPS 缓存。 */
std::vector<uint8_t> g_h265_vps_annexb;
/** @brief 带 Annex B 起始码的 H.265 SPS 缓存。 */
std::vector<uint8_t> g_h265_sps_annexb;
/** @brief 带 Annex B 起始码的 H.265 PPS 缓存。 */
std::vector<uint8_t> g_h265_pps_annexb;
/// VENC 取流只在编码线程中调用，复用缓冲区避免每帧分配和重复扩容。
static std::vector<ot_venc_pack> g_venc_stream_packs;
/** @brief 跨 VENC pack 累积当前访问单元的字节缓冲。 */
static std::vector<td_u8> g_venc_au_buf;

/** @brief 单调微秒时钟，用于区分帧拷贝与硬件提交耗时。 */
static uint64_t media_time_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace
{
/**
 * @brief 把管线停止请求转换为 FFmpeg 阻塞 I/O 中断标志。
 * @param opaque 回调上下文指针；不转移对象所有权。
 * @return 1 表示应中断 FFmpeg I/O；0 表示继续。
 */
static int ffmpeg_interrupt_callback(void *opaque)
{
    const RtspPacketQueue *queue = static_cast<const RtspPacketQueue *>(opaque);
    if (!g_running)
        return 1;
    if (queue && queue->stop_requested && queue->stop_requested->load())
        return 1;
    return 0;
}

/**
 * @brief 每轮只申请一个 AVPacket，读取成功后转移给队列；读取失败或过滤掉非视频流时立即释放，
 * @param arg 回调上下文指针；不转移对象所有权。
 * @return 返回 NULL。
 */
static void *rtsp_packet_reader_thread(void *arg)
{
    RtspPacketQueue *queue = static_cast<RtspPacketQueue *>(arg);
    int consecutive_failures = 0;
    while (1)
    {
        // 每轮只申请一个 AVPacket，读取成功后转移给队列；读取失败或过滤掉非视频流时立即释放，
        // 避免网络异常期间不断累积 FFmpeg packet 对象。
        AVPacket *packet = av_packet_alloc();
        if (!packet)
        {
            queue->read_ret = AVERROR(ENOMEM);
            break;
        }

        // av_read_frame() 负责从 RTSP 会话中取出一个压缩包；它可能被 interrupt_callback 中断，
        // 因此退出请求不会被网络超时无限期阻塞。
        const int ret = av_read_frame(queue->fmt_ctx, packet);
        if (ret < 0)
        {
            av_packet_free(&packet);
            if (!g_running || (queue->stop_requested && queue->stop_requested->load()))
            {
                queue->read_ret = AVERROR_EXIT;
                break;
            }
            if (ret != AVERROR_EOF && ++consecutive_failures < 30)
            {
                usleep(10000);
                continue;
            }
            queue->read_ret = ret;
            break;
        }
        consecutive_failures = 0;

        if (packet->stream_index != queue->video_stream_index)
        {
            av_packet_free(&packet);
            continue;
        }

        pthread_mutex_lock(&queue->mutex);
        if (queue->stop || !g_running ||
            (queue->stop_requested && queue->stop_requested->load()))
        {
            pthread_mutex_unlock(&queue->mutex);
            av_packet_free(&packet);
            break;
        }

        if (queue->packets.size() >= kRtspPacketQueueCapacity)
        {
            // 队列达到上限时不能继续盲目堆积旧帧，否则解码延迟会不断增长。
            // 清空旧包并等待下一个关键帧，让解码器从完整参考帧重新建立上下文。
            queue->overload_resets++;
            queue->decoder_reset_pending = 1;
            queue->drop_until_keyframe = 1;
            while (!queue->packets.empty())
            {
                AVPacket *stale_packet = queue->packets.front();
                queue->packets.pop_front();
                av_packet_free(&stale_packet);
                queue->dropped_packets++;
            }
        }

        if (queue->drop_until_keyframe)
        {
            // 丢弃关键帧之前的 P/B 帧，因为它们依赖已经被清掉的参考帧，单独送入解码器通常只会产生错误。
            if ((packet->flags & AV_PKT_FLAG_KEY) == 0)
            {
                queue->dropped_packets++;
                pthread_mutex_unlock(&queue->mutex);
                av_packet_free(&packet);
                continue;
            }
            queue->drop_until_keyframe = 0;
        }

        queue->packets.push_back(packet);
        if (queue->packets.size() > queue->max_depth)
            queue->max_depth = queue->packets.size();
        // 唤醒正在等待数据的解码线程；锁仍由生产者持有，消费者醒来后会重新检查队列条件。
        pthread_cond_signal(&queue->not_empty);
        pthread_mutex_unlock(&queue->mutex);
    }

    pthread_mutex_lock(&queue->mutex);
    queue->done = 1;
    pthread_cond_broadcast(&queue->not_empty);
    pthread_mutex_unlock(&queue->mutex);
    return NULL;
}

/**
 * @brief 初始化 RTSP 有界包队列与同步对象并启动拉包线程。
 * @param queue RTSP 有界包队列，访问需遵循其 mutex/condition 约定。
 * @param fmt_ctx FFmpeg 解析器、解码器、解复用上下文或视频流参数。
 * @param video_stream_index 视频流索引，或用于接收该索引的输出指针。
 * @return pthread_create 的返回值：0 表示成功，非 0 为线程创建错误码。
 */
static int rtsp_packet_queue_start(RtspPacketQueue *queue,
                                    AVFormatContext *fmt_ctx,
                                    int video_stream_index)
{
    // 保存解复用上下文和视频流索引，初始化互斥量及两个条件变量，再创建唯一拉包线程；
    // 线程创建返回码直接交给上层。
    queue->fmt_ctx = fmt_ctx;
    queue->video_stream_index = video_stream_index;
    queue->stop = 0;
    queue->done = 0;
    queue->read_ret = 0;
    queue->drop_until_keyframe = 0;
    queue->decoder_reset_pending = 0;
    queue->dropped_packets = 0;
    queue->overload_resets = 0;
    queue->max_depth = 0;
    pthread_mutex_init(&queue->mutex, NULL);
    pthread_cond_init(&queue->not_empty, NULL);
    pthread_cond_init(&queue->not_full, NULL);

    return pthread_create(&queue->thread, NULL, rtsp_packet_reader_thread, queue);
}

}

// 从 RTSP 包队列中取出下一帧编码数据，并在必要时通知解码器重置。
// 这里采用有界队列 + 条件变量的方式，既能缓冲网络抖动导致的短时波动，
// 也能在队列过载时主动丢帧并触发关键帧重置，避免卡住整个视频链路。
/*
 * @brief 从 RTSP 有界队列取出一个压缩包，同时返回是否需要重置解码器。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int rtsp_packet_queue_pop(RtspPacketQueue *queue, AVPacket *packet,
                          int *reset_decoder)
{
    pthread_mutex_lock(&queue->mutex);
    // 队列为空时最多等待 200 ms，定时唤醒可以同时检查全局退出状态和 stop_requested，
    // 避免条件变量没有信号时线程无法结束。
    while (queue->packets.empty() && !queue->done && g_running &&
           (!queue->stop_requested || !queue->stop_requested->load()))
    {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 200 * 1000 * 1000;
        if (deadline.tv_nsec >= 1000 * 1000 * 1000)
        {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000 * 1000 * 1000;
        }
        (void)pthread_cond_timedwait(&queue->not_empty, &queue->mutex, &deadline);
    }

    if (queue->packets.empty())
    {
        const int ret = (!g_running ||
                         (queue->stop_requested && queue->stop_requested->load()))
                            ? AVERROR_EXIT
                            : (queue->read_ret != 0 ? queue->read_ret : AVERROR_EOF);
        pthread_mutex_unlock(&queue->mutex);
        return ret;
    }

    AVPacket *queued_packet = queue->packets.front();
    queue->packets.pop_front();
    if (reset_decoder)
        // decoder_reset_pending 只通知一次；消费该标志后立即清零，避免后续正常帧重复触发 reset。
        *reset_decoder = queue->decoder_reset_pending;
    queue->decoder_reset_pending = 0;
    pthread_cond_signal(&queue->not_full);
    pthread_mutex_unlock(&queue->mutex);

    av_packet_move_ref(packet, queued_packet);
    av_packet_free(&queued_packet);
    return 0;
}

/*
 * @brief 停止 RTSP 读取线程，唤醒等待者并释放队列中尚未消费的 AVPacket。
 */
void rtsp_packet_queue_stop(RtspPacketQueue *queue)
{
    // 先广播唤醒所有等待线程，再 join 读取线程；顺序不能反过来，否则 reader 可能还在条件变量上睡眠。
    pthread_mutex_lock(&queue->mutex);
    queue->stop = 1;
    pthread_cond_broadcast(&queue->not_empty);
    pthread_cond_broadcast(&queue->not_full);
    pthread_mutex_unlock(&queue->mutex);

    pthread_join(queue->thread, NULL);
    while (!queue->packets.empty())
    {
        AVPacket *packet = queue->packets.front();
        queue->packets.pop_front();
        av_packet_free(&packet);
    }
    pthread_cond_destroy(&queue->not_empty);
    pthread_cond_destroy(&queue->not_full);
    pthread_mutex_destroy(&queue->mutex);
}

// 通过 FFmpeg 打开 RTSP 流，并创建后台读取线程把数据放入 packet queue。
// 这层分离的意义在于：网络 I/O 和解码/推理是不同阶段，前者负责稳定拉流，后者负责处理帧率和状态机，
// 这样在网络抖动或丢包时可以更容易做级联处理而不直接吞掉解码线程。
/*
 * @brief 打开 RTSP 输入、探测视频流参数，并启动后台线程读取压缩视频包。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int rtsp_pull_stream(const char *rtsp_url, AVFormatContext **fmt_ctx,
                     int *video_stream_index, AVCodecParameters **codecpar,
                     RtspPacketQueue *packet_queue)
{
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "rtsp_transport", "tcp", 0);
    av_dict_set(&opts, "stimeout", "5000000", 0);

    // FFmpeg 的格式上下文用于管理 RTSP 会话和流信息；这里先创建上下文，再绑定中断回调，
    // 让网络读取线程和退出信号可以协同工作，避免长时间阻塞在 av_read_frame() 时无法响应停止命令。
    *fmt_ctx = avformat_alloc_context();
    if (!*fmt_ctx)
    {
        fprintf(stderr, "Cannot allocate RTSP format context\n");
        av_dict_free(&opts);
        return -1;
    }
    (*fmt_ctx)->interrupt_callback.callback = ffmpeg_interrupt_callback;
    (*fmt_ctx)->interrupt_callback.opaque = packet_queue;

    // avformat_open_input() 建立 RTSP 连接并解析流头；这里指定 TCP 传输和 5s 超时，
    // 主要是为了兼容网络抖动场景，避免 UDP 端口问题导致流连接不稳定。
    if (avformat_open_input(fmt_ctx, rtsp_url, NULL, &opts) < 0)
    {
        fprintf(stderr, "Cannot open RTSP input: %s\n", rtsp_url);
        av_dict_free(&opts);
        return -1;
    }
    av_dict_free(&opts);

    // avformat_find_stream_info() 会探测流的元数据和编码参数，后续才能定位 video stream index、
    // 判断 H264/H265，确保后面的 parser 和 decoder 配置一致。
    if (avformat_find_stream_info(*fmt_ctx, NULL) < 0)
    {
        fprintf(stderr, "Cannot find stream info\n");
        return -1;
    }

    *video_stream_index = -1;
    for (unsigned int i = 0; i < (*fmt_ctx)->nb_streams; ++i)
    {
        if ((*fmt_ctx)->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
        {
            *video_stream_index = (int)i;
            break;
        }
    }
    if (*video_stream_index == -1)
    {
        fprintf(stderr, "No video stream found\n");
        return -1;
    }

    *codecpar = (*fmt_ctx)->streams[*video_stream_index]->codecpar;
    const enum AVCodecID codec_id = (*codecpar)->codec_id;
    if (codec_id != AV_CODEC_ID_H264 && codec_id != AV_CODEC_ID_HEVC)
    {
        fprintf(stderr, "Unsupported codec (only H.264/H.265)\n");
        return -1;
    }
    printf("Codec: %s\n", codec_id == AV_CODEC_ID_H264 ? "H.264" : "H.265");

    // 启动后台读取线程后，主线程只负责解码和推理，不再直接阻塞在 RTSP 读取上，
    // 这样更符合“解耦网络 I/O 与视频处理”的设计，也方便丢包和重置策略集中处理。
    if (rtsp_packet_queue_start(packet_queue, *fmt_ctx, *video_stream_index) != 0)
    {
        fprintf(stderr, "Cannot start RTSP packet reader thread\n");
        return -1;
    }
    fprintf(stderr, "RTSP packet reader started, queue_capacity=%zu\n",
            kRtspPacketQueueCapacity);
    return 0;
}

/**
 * @brief VDEC 采用“按帧”发送模式，因此每个 parser 产出的 AU 都标记 end_of_frame，
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param size 对应数据区的有效长度，单位为字节。
 * @param pts 当前媒体单元的时间戳，时基由对应调用链决定。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
static td_s32 mpp_decoder_send_au(const td_u8 *data, td_u32 size, td_u64 pts)
{
    ot_vdec_stream stream;
    if (!g_mpp_decode_ctx.enabled || !data || size == 0)
        return TD_FAILURE;
    (void)memset_s(&stream, sizeof(stream), 0, sizeof(stream));
    stream.addr = const_cast<td_u8 *>(data);
    stream.len = size;
    stream.pts = pts;
    stream.end_of_frame = TD_TRUE;
    stream.end_of_stream = TD_FALSE;
    stream.need_display = TD_TRUE;
    stream.private_data = g_mpp_decode_ctx.stream_seq++;
    // VDEC 采用“按帧”发送模式，因此每个 parser 产出的 AU 都标记 end_of_frame，
    // 并通过 PTS/private_data 将输入包与后续输出帧关联起来。
    return ss_mpi_vdec_send_stream(g_mpp_decode_ctx.vdec_chn, &stream, 50);
}

/**
 * @brief 读取并打印 VDEC 状态以辅助诊断解码停滞。
 */
static void mpp_decoder_log_status()
{
    // 从 SDK 查询 VDEC 通道状态，记录已接收字节、帧数及缓冲占用；
    // 此路径只诊断，不修改解码队列。
    ot_vdec_chn_status status;
    (void)memset_s(&status, sizeof(status), 0, sizeof(status));
    const td_s32 ret = ss_mpi_vdec_query_status(g_mpp_decode_ctx.vdec_chn, &status);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[mpp-dec] query status failed ret=%#x\n", ret);
        return;
    }
    fprintf(stderr,
            "[mpp-dec] status started=%d left_bytes=%u left_frames=%u decoded_wait=%u recv=%u decoded=%u "
            "size=%ux%u err{pic_size=%d protocol=%d ref=%d pic_buf=%d format=%d unsupported=%d pack=%d over=%d}\n",
            status.is_started, status.left_stream_bytes, status.left_stream_frames,
            status.left_decoded_frames, status.recv_stream_frames, status.dec_stream_frames,
            status.width, status.height, status.dec_err.set_pic_size_err,
            status.dec_err.set_protocol_num_err, status.dec_err.set_ref_num_err,
            status.dec_err.set_pic_buf_size_err, status.dec_err.format_err,
            status.dec_err.stream_unsupport, status.dec_err.pack_err,
            status.dec_err.stream_size_over);
}

/**
 * @brief VDEC 与 VPSS 已通过 MPP bind 连接，这里直接从 VPSS 用户通道取出解码后的线性 YUV 帧。
 * @param frame_info MPP 视频帧描述，使用后须由所属模块归还底层帧。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @param milli_sec 超时或等待间隔，单位为毫秒。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
static td_s32 mpp_decoder_get_frame(ot_video_frame_info *frame_info, AVFrame *frame,
                                    td_s32 milli_sec)
{
    static td_u32 get_error_count = 0;
    if (!frame_info || !frame || !g_mpp_decode_ctx.enabled)
        return TD_FAILURE;

    (void)memset_s(frame_info, sizeof(*frame_info), 0, sizeof(*frame_info));
    // VDEC 与 VPSS 已通过 MPP bind 连接，这里直接从 VPSS 用户通道取出解码后的线性 YUV 帧。
    td_s32 ret = ss_mpi_vpss_get_chn_frame(g_mpp_decode_ctx.vpss_grp,
                                           g_mpp_decode_ctx.vpss_chn,
                                           frame_info, milli_sec);
    if (ret != TD_SUCCESS)
    {
        if (ret != OT_ERR_VPSS_BUF_EMPTY &&
            (++get_error_count <= 3 || (get_error_count % 500) == 0))
        {
            fprintf(stderr, "[mpp-dec] get VPSS frame failed ret=%#x wait_ms=%d errors=%u\n",
                    ret, milli_sec, get_error_count);
        }
        return ret;
    }

    ot_video_frame *video_frame = &frame_info->video_frame;
    const td_u32 y_map_size = video_frame->stride[0] * video_frame->height;
    const td_u32 uv_map_size = video_frame->stride[1] * (video_frame->height / 2);
    // CPU 在这两块内存上进行推理拷贝、OSD 和 JPEG 读取；非缓存映射会把整帧
    // 拷贝变成慢速设备内存访问。取得硬件帧后同步缓存，再交给 CPU 处理。
    td_u8 *y_addr = (td_u8 *)ss_mpi_sys_mmap_cached(video_frame->phys_addr[0], y_map_size);
    if (!y_addr)
    {
        (void)ss_mpi_vpss_release_chn_frame(g_mpp_decode_ctx.vpss_grp,
                                            g_mpp_decode_ctx.vpss_chn, frame_info);
        return TD_FAILURE;
    }
    td_u8 *uv_addr = (td_u8 *)ss_mpi_sys_mmap_cached(video_frame->phys_addr[1], uv_map_size);
    if (!uv_addr)
    {
        (void)ss_mpi_sys_munmap(y_addr, y_map_size);
        (void)ss_mpi_vpss_release_chn_frame(g_mpp_decode_ctx.vpss_grp,
                                            g_mpp_decode_ctx.vpss_chn, frame_info);
        return TD_FAILURE;
    }

    const td_s32 sync_y = ss_mpi_sys_flush_cache(video_frame->phys_addr[0], y_addr, y_map_size);
    const td_s32 sync_uv = ss_mpi_sys_flush_cache(video_frame->phys_addr[1], uv_addr, uv_map_size);
    if (sync_y != TD_SUCCESS || sync_uv != TD_SUCCESS)
    {
        fprintf(stderr, "[video] VPSS cache acquire failed y=%#x uv=%#x\n", sync_y, sync_uv);
        (void)ss_mpi_sys_munmap(y_addr, y_map_size);
        (void)ss_mpi_sys_munmap(uv_addr, uv_map_size);
        (void)ss_mpi_vpss_release_chn_frame(g_mpp_decode_ctx.vpss_grp,
                                            g_mpp_decode_ctx.vpss_chn, frame_info);
        return TD_FAILURE;
    }

    av_frame_unref(frame);
    frame->format = AV_PIX_FMT_NV21;
    frame->width = (int)video_frame->width;
    frame->height = (int)video_frame->height;
    frame->pts = (int64_t)video_frame->pts;
    frame->data[0] = y_addr;
    frame->data[1] = uv_addr;
    frame->linesize[0] = (int)video_frame->stride[0];
    frame->linesize[1] = (int)video_frame->stride[1];
    // AVFrame 这里只是借用 MPP 映射地址，并没有复制像素数据；调用方使用完后必须执行 release_frame。
    return TD_SUCCESS;
}

/*
 * @brief 解除 AVFrame 对 MPP 映射地址的引用，并把 VPSS 帧归还到底层缓冲池。
 */
void mpp_decoder_release_frame(ot_video_frame_info *frame_info, AVFrame *frame)
{
    if (!frame_info || !frame)
        return;
    const td_u32 y_map_size = frame_info->video_frame.stride[0] *
                              frame_info->video_frame.height;
    const td_u32 uv_map_size = frame_info->video_frame.stride[1] *
                               (frame_info->video_frame.height / 2);
    if (frame->data[0])
    {
        // 归还前清理 CPU 绘制留下的脏缓存，避免下次硬件复用时旧数据回写。
        const td_s32 ret = ss_mpi_sys_flush_cache(frame_info->video_frame.phys_addr[0], frame->data[0], y_map_size);
        if (ret != TD_SUCCESS)
            fprintf(stderr, "[video] VPSS cache release Y failed ret=%#x\n", ret);
        (void)ss_mpi_sys_munmap(frame->data[0], y_map_size);
    }
    if (frame->data[1])
    {
        const td_s32 ret = ss_mpi_sys_flush_cache(frame_info->video_frame.phys_addr[1], frame->data[1], uv_map_size);
        if (ret != TD_SUCCESS)
            fprintf(stderr, "[video] VPSS cache release UV failed ret=%#x\n", ret);
        (void)ss_mpi_sys_munmap(frame->data[1], uv_map_size);
    }
    frame->data[0] = NULL;
    frame->data[1] = NULL;
    // 先解除用户态映射，再归还 VPSS 帧引用；这样底层 buffer 回池后不会继续被用户态访问。
    (void)ss_mpi_vpss_release_chn_frame(g_mpp_decode_ctx.vpss_grp,
                                        g_mpp_decode_ctx.vpss_chn, frame_info);
    av_frame_unref(frame);
}

// 把 RTSP 读取到的 H.264/H.265 数据按 AU（Access Unit）粒度送入 MPP 解码器。
// 这里会先用 parser 分离出单个编码单元，再送入 VDEC；成功后再次从 VPSS 取出解码后的 YUV 数据，
// 供上层做检测、录制或编码转发。这个函数是视频链路中最关键的“解码桥接层”。
/*
 * @brief 将 RTSP 压缩包通过 FFmpeg parser 拆成 AU，送入 VDEC，并尝试取出一帧 VPSS 输出。
 * @return 1 表示取得一帧；0 表示暂未取得帧；负值表示失败或输入结束，按调用路径处理。
 */
int mpp_decode_frame(RtspPacketQueue *packet_queue, AVCodecParserContext *parser_ctx,
                     AVCodecContext *dec_ctx, AVFrame *dec_frame,
                     ot_video_frame_info *mpp_frame_info, int *reset_decoder)
{
    AVPacket *pkt = av_packet_alloc();
    if (!pkt)
    {
        fprintf(stderr, "Failed to allocate packet\n");
        return -1;
    }

    int ret = rtsp_packet_queue_pop(packet_queue, pkt, reset_decoder);
    if (ret < 0)
    {
        av_packet_free(&pkt);
        return ret;
    }

    const uint8_t *parse_data = pkt->data;
    int parse_size = pkt->size;
    // 一个 FFmpeg packet 不一定恰好对应一个完整 AU，因此通过 av_parser_parse2() 循环拆出完整编码单元，
    // 再逐个提交给 VDEC，避免把半帧或多个帧混在一次硬件提交中。
    while (parse_size > 0)
    {
        uint8_t *au_data = NULL;
        int au_size = 0;
        const int consumed = av_parser_parse2(parser_ctx, dec_ctx,
                                              &au_data, &au_size,
                                              parse_data, parse_size,
                                              pkt->pts, pkt->dts, pkt->pos);
        if (consumed < 0)
        {
            fprintf(stderr, "[relay] codec parser failed\n");
            av_packet_free(&pkt);
            return -1;
        }
        parse_data += consumed;
        parse_size -= consumed;
        if (au_size <= 0)
        {
            if (consumed == 0)
                break;
            continue;
        }

        AVPacket *au_pkt = av_packet_alloc();
        if (!au_pkt)
        {
            fprintf(stderr, "Cannot allocate au packet\n");
            av_packet_free(&pkt);
            return -1;
        }
        if (av_new_packet(au_pkt, au_size) < 0)
        {
            fprintf(stderr, "Cannot allocate au data\n");
            av_packet_free(&au_pkt);
            av_packet_free(&pkt);
            return -1;
        }
        memcpy(au_pkt->data, au_data, au_size);
        au_pkt->pts = parser_ctx->pts;
        au_pkt->dts = parser_ctx->dts;

        // 没有有效 PTS 时使用递增序号兜底，确保 MPP 仍能为输出帧建立单调时间参考。
        const td_u64 mpp_pts = (au_pkt->pts == AV_NOPTS_VALUE)
                                   ? g_mpp_decode_ctx.stream_seq
                                   : (td_u64)au_pkt->pts;
        const td_s32 send_ret = mpp_decoder_send_au(au_pkt->data,
                                                    (td_u32)au_pkt->size, mpp_pts);
        if (send_ret != TD_SUCCESS)
        {
            static uint64_t send_fail_count = 0;
            if (++send_fail_count <= 5 || (send_fail_count % 100) == 0)
            {
                fprintf(stderr, "[mpp-dec] send AU failed ret=%#x size=%d count=%llu\n",
                        send_ret, au_pkt->size,
                        (unsigned long long)send_fail_count);
                if (send_fail_count <= 5)
                    mpp_decoder_log_status();
            }
        }
        av_packet_free(&au_pkt);
    }
    av_packet_free(&pkt);

    if (g_mpp_decode_ctx.enabled && dec_frame)
    {
        ot_video_frame_info mpp_frame;
        // 发送 AU 后立即尝试取一帧；硬件解码可能尚未产出，此时返回 0，由上层下一轮继续拉取。
        const int get_ret = mpp_decoder_get_frame(&mpp_frame, dec_frame, 0);
        if (get_ret == TD_SUCCESS)
        {
            *mpp_frame_info = mpp_frame;
            return 1;
        }
    }
    return 0;
}

/*
 * @brief 按初始化的逆序停止并销毁 VDEC、VPSS、模块池和系统绑定。
 */
void mpp_decoder_deinit()
{
    // 按成功标志逆序解除绑定、停用 VPSS 通道、释放附加池并销毁 VDEC；
    // 每一步清除标志，允许部分初始化失败后进入同一清理函数。
    ot_mpp_chn src_chn;
    ot_mpp_chn dst_chn;
    (void)memset_s(&src_chn, sizeof(src_chn), 0, sizeof(src_chn));
    (void)memset_s(&dst_chn, sizeof(dst_chn), 0, sizeof(dst_chn));
    src_chn.mod_id = OT_ID_VDEC;
    src_chn.dev_id = 0;
    src_chn.chn_id = g_mpp_decode_ctx.vdec_chn;
    dst_chn.mod_id = OT_ID_VPSS;
    dst_chn.dev_id = g_mpp_decode_ctx.vpss_grp;
    dst_chn.chn_id = 0;

    if (g_mpp_decode_ctx.bound)
    {
        fprintf(stderr, "[mpp-dec] unbind ret=%#x\n",
                ss_mpi_sys_unbind(&src_chn, &dst_chn));
        g_mpp_decode_ctx.bound = 0;
    }
    if (g_mpp_decode_ctx.vpss_chn_enabled)
    {
        fprintf(stderr, "[mpp-dec] disable VPSS chn ret=%#x\n",
                ss_mpi_vpss_disable_chn(g_mpp_decode_ctx.vpss_grp,
                                         g_mpp_decode_ctx.vpss_chn));
        g_mpp_decode_ctx.vpss_chn_enabled = 0;
    }
    if (g_mpp_decode_ctx.vpss_pool_attached)
    {
        fprintf(stderr, "[mpp-dec] detach VPSS pool ret=%#x\n",
                ss_mpi_vpss_detach_chn_vb_pool(g_mpp_decode_ctx.vpss_grp,
                                               g_mpp_decode_ctx.vpss_chn));
        g_mpp_decode_ctx.vpss_pool_attached = 0;
    }
    if (g_mpp_decode_ctx.vpss_started)
    {
        fprintf(stderr, "[mpp-dec] stop VPSS grp ret=%#x\n",
                ss_mpi_vpss_stop_grp(g_mpp_decode_ctx.vpss_grp));
        g_mpp_decode_ctx.vpss_started = 0;
    }
    if (g_mpp_decode_ctx.vpss_created)
    {
        fprintf(stderr, "[mpp-dec] destroy VPSS grp ret=%#x\n",
                ss_mpi_vpss_destroy_grp(g_mpp_decode_ctx.vpss_grp));
        g_mpp_decode_ctx.vpss_created = 0;
    }
    if (g_mpp_decode_ctx.vdec_started)
    {
        fprintf(stderr, "[mpp-dec] stop VDEC ret=%#x\n",
                ss_mpi_vdec_stop_recv_stream(g_mpp_decode_ctx.vdec_chn));
        g_mpp_decode_ctx.vdec_started = 0;
    }
    if (g_mpp_decode_ctx.vdec_created)
    {
        fprintf(stderr, "[mpp-dec] destroy VDEC ret=%#x\n",
                ss_mpi_vdec_destroy_chn(g_mpp_decode_ctx.vdec_chn));
        g_mpp_decode_ctx.vdec_created = 0;
    }
    if (g_mpp_decode_ctx.vdec_mod_pool_inited)
    {
        fprintf(stderr, "[mpp-dec] exit VDEC module pool ret=%#x\n",
                ss_mpi_vb_exit_mod_common_pool(OT_VB_UID_VDEC));
        g_mpp_decode_ctx.vdec_mod_pool_inited = 0;
    }
    g_mpp_decode_ctx.enabled = 0;
}

// 初始化 MPP 解码链路：VDEC -> VPSS -> 用户态输出。
// 这里不仅创建了 decoder 和 vpss，还绑定了视频缓冲池，并配置了输出格式为 NV21，
// 这样后续推理和显示都可以统一用一套 YUV 数据格式，减少跨模块的数据转换成本。
/*
 * @brief 初始化 VDEC、VPSS、模块缓冲池以及 VDEC 到 VPSS 的 MPP 绑定链路。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
td_s32 mpp_decoder_init(td_u32 width, td_u32 height, ot_payload_type type,
                        ot_vb_pool venc_vb_pool)
{
    ot_vdec_chn_attr vdec_attr;
    ot_vdec_chn_param vdec_param;
    ot_vdec_mod_param mod_param;
    ot_vb_cfg vdec_vb_cfg;
    ot_vpss_grp_attr grp_attr;
    ot_vpss_chn_attr chn_attr;
    ot_mpp_chn src_chn;
    ot_mpp_chn dst_chn;
    td_s32 ret;
    const td_u32 linear_y_size = g_mpp_decode_ctx.linear_y_size;
    const td_u32 linear_buf_size = g_mpp_decode_ctx.linear_buf_size;
    const td_u32 vdec_pic_size = g_mpp_decode_ctx.vdec_pic_size;
    const td_u32 vdec_tmv_size = g_mpp_decode_ctx.vdec_tmv_size;

    (void)memset_s(&g_mpp_decode_ctx, sizeof(g_mpp_decode_ctx), 0,
                   sizeof(g_mpp_decode_ctx));
    g_mpp_decode_ctx.vdec_chn = 0;
    g_mpp_decode_ctx.vpss_grp = 0;
    g_mpp_decode_ctx.vpss_chn = 0;
    g_mpp_decode_ctx.linear_y_size = linear_y_size;
    g_mpp_decode_ctx.linear_buf_size = linear_buf_size;
    g_mpp_decode_ctx.vdec_pic_size = vdec_pic_size;
    g_mpp_decode_ctx.vdec_tmv_size = vdec_tmv_size;

    // 为 VDEC 申请解码用的 Video Buffer Pool；不同编码类型的 TMV/参考帧需求不同，
    // 因此 H264/H265 分别设置不同的 pool cnt 与 blk size，确保解码器不会在高分辨率或 B 帧场景中缺缓冲。
    (void)memset_s(&vdec_vb_cfg, sizeof(vdec_vb_cfg), 0, sizeof(vdec_vb_cfg));
    vdec_vb_cfg.max_pool_cnt = type == OT_PT_H264 ? 1 : 2;
    vdec_vb_cfg.common_pool[0].blk_cnt = 4;
    vdec_vb_cfg.common_pool[0].blk_size = vdec_pic_size;
    vdec_vb_cfg.common_pool[0].remap_mode = OT_VB_REMAP_MODE_NOCACHE;
    if (type != OT_PT_H264)
    {
        vdec_vb_cfg.common_pool[1].blk_cnt = 3;
        vdec_vb_cfg.common_pool[1].blk_size = vdec_tmv_size;
        vdec_vb_cfg.common_pool[1].remap_mode = OT_VB_REMAP_MODE_NOCACHE;
    }

    // ss_mpi_vb_set_mod_pool_cfg()/ss_mpi_vb_init_mod_common_pool() 负责为 VDEC 分配公共 buffer，
    // 后续 vdec_create_chn、vpss_attach_chn_vb_pool 等 API 都依赖这些 buffer 能力。
    (void)ss_mpi_vb_exit_mod_common_pool(OT_VB_UID_VDEC);
    ret = ss_mpi_vb_set_mod_pool_cfg(OT_VB_UID_VDEC, &vdec_vb_cfg);
    fprintf(stderr, "[mpp-dec] set VDEC module pool ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    ret = ss_mpi_vb_init_mod_common_pool(OT_VB_UID_VDEC);
    fprintf(stderr, "[mpp-dec] init VDEC module pool ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.vdec_mod_pool_inited = 1;

    (void)memset_s(&mod_param, sizeof(mod_param), 0, sizeof(mod_param));
    ret = ss_mpi_vdec_get_mod_param(&mod_param);
    fprintf(stderr, "[mpp-dec] get VDEC module param ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    mod_param.vb_src = OT_VB_SRC_MOD;
    // 将 VDEC 的 buffer 来源指定为模块公共池，使解码器使用前面配置的专用资源，
    // 避免和系统默认池混用导致块大小或数量不满足要求。
    ret = ss_mpi_vdec_set_mod_param(&mod_param);
    fprintf(stderr, "[mpp-dec] set VDEC vb_src=MOD ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;

    // ss_mpi_vdec_create_chn() 创建真正的 MPP 解码通道；参数中 pic_width/pic_height、
    // frame_buf_cnt 和 video_attr.ref_frame_num 是为了适配当前分辨率下的帧缓存需求，并保持 H264/H265 的参考帧处理一致。
    (void)memset_s(&vdec_attr, sizeof(vdec_attr), 0, sizeof(vdec_attr));
    vdec_attr.type = type;
    vdec_attr.mode = OT_VDEC_SEND_MODE_FRAME;
    vdec_attr.pic_width = width;
    vdec_attr.pic_height = height;
    vdec_attr.stream_buf_size = width * height;
    vdec_attr.frame_buf_size = vdec_pic_size;
    vdec_attr.frame_buf_cnt = 4;
    vdec_attr.video_attr.ref_frame_num = 2;
    vdec_attr.video_attr.temporal_mvp_en = type == OT_PT_H264 ? TD_FALSE : TD_TRUE;
    vdec_attr.video_attr.tmv_buf_size = type == OT_PT_H264 ? 0 : vdec_tmv_size;
    ret = ss_mpi_vdec_create_chn(g_mpp_decode_ctx.vdec_chn, &vdec_attr);
    fprintf(stderr, "[mpp-dec] create VDEC ret=%#x size=%ux%u type=%d\n",
            ret, width, height, type);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.vdec_created = 1;

    (void)memset_s(&vdec_param, sizeof(vdec_param), 0, sizeof(vdec_param));
    ret = ss_mpi_vdec_get_chn_param(g_mpp_decode_ctx.vdec_chn, &vdec_param);
    fprintf(stderr, "[mpp-dec] get VDEC channel param ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    vdec_param.video_param.dec_mode = type == OT_PT_H264 ? OT_VIDEO_DEC_MODE_IP : OT_VIDEO_DEC_MODE_IPB;
    vdec_param.video_param.compress_mode = OT_COMPRESS_MODE_NONE;
    vdec_param.video_param.video_format = OT_VIDEO_FORMAT_TILE_64x16;
    vdec_param.video_param.out_order = OT_VIDEO_OUT_ORDER_DEC;
    vdec_param.display_frame_num = 1;
    ret = ss_mpi_vdec_set_chn_param(g_mpp_decode_ctx.vdec_chn, &vdec_param);
    fprintf(stderr, "[mpp-dec] set VDEC channel param ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    ret = ss_mpi_vdec_set_display_mode(g_mpp_decode_ctx.vdec_chn,
                                       OT_VIDEO_DISPLAY_MODE_PREVIEW);
    fprintf(stderr, "[mpp-dec] set VDEC preview mode ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    ret = ss_mpi_vdec_start_recv_stream(g_mpp_decode_ctx.vdec_chn);
    fprintf(stderr, "[mpp-dec] start VDEC ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.vdec_started = 1;

    // ss_mpi_vpss_create_grp()/start_grp() 负责建立视频后处理组；这里选用 YVU_SEMIPLANAR_420,
    // 这是后续 NV21 处理和 YOLO 推理最常见的 YUV 420 格式，能减少不必要的颜色空间转换。
    (void)memset_s(&grp_attr, sizeof(grp_attr), 0, sizeof(grp_attr));
    grp_attr.max_width = width;
    grp_attr.max_height = height;
    grp_attr.dynamic_range = OT_DYNAMIC_RANGE_SDR8;
    grp_attr.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    grp_attr.dei_mode = OT_VPSS_DEI_MODE_OFF;
    grp_attr.frame_rate.src_frame_rate = -1;
    grp_attr.frame_rate.dst_frame_rate = -1;
    ret = ss_mpi_vpss_create_grp(g_mpp_decode_ctx.vpss_grp, &grp_attr);
    fprintf(stderr, "[mpp-dec] create VPSS ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.vpss_created = 1;
    ret = ss_mpi_vpss_start_grp(g_mpp_decode_ctx.vpss_grp);
    fprintf(stderr, "[mpp-dec] start VPSS ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.vpss_started = 1;

    (void)memset_s(&chn_attr, sizeof(chn_attr), 0, sizeof(chn_attr));
    chn_attr.width = width;
    chn_attr.height = height;
    chn_attr.depth = 4;
    chn_attr.chn_mode = OT_VPSS_CHN_MODE_USER;
    chn_attr.video_format = OT_VIDEO_FORMAT_LINEAR;
    chn_attr.dynamic_range = OT_DYNAMIC_RANGE_SDR8;
    chn_attr.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    chn_attr.compress_mode = OT_COMPRESS_MODE_NONE;
    chn_attr.frame_rate.src_frame_rate = -1;
    chn_attr.frame_rate.dst_frame_rate = -1;
    ret = ss_mpi_vpss_set_chn_attr(g_mpp_decode_ctx.vpss_grp,
                                   g_mpp_decode_ctx.vpss_chn, &chn_attr);
    fprintf(stderr, "[mpp-dec] set VPSS chn ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    ret = ss_mpi_vpss_set_chn_vb_src(g_mpp_decode_ctx.vpss_grp,
                                     g_mpp_decode_ctx.vpss_chn, OT_VB_SRC_USER);
    fprintf(stderr, "[mpp-dec] set VPSS vb_src=USER ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    ret = ss_mpi_vpss_attach_chn_vb_pool(g_mpp_decode_ctx.vpss_grp,
                                         g_mpp_decode_ctx.vpss_chn, venc_vb_pool);
    fprintf(stderr, "[mpp-dec] attach VPSS private pool=%u ret=%#x\n",
            venc_vb_pool, ret);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.vpss_pool_attached = 1;
    // VPSS 通道启用后，解码帧才会真正进入用户态可取的输出队列；因此必须在 bind 之前完成配置。
    ret = ss_mpi_vpss_enable_chn(g_mpp_decode_ctx.vpss_grp,
                                 g_mpp_decode_ctx.vpss_chn);
    fprintf(stderr, "[mpp-dec] enable VPSS chn ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.vpss_chn_enabled = 1;

    // ss_mpi_sys_bind() 把 VDEC 输出和 VPSS 输入绑定起来，这一步是整个 MPP 链路完成的关键，
    // 之后 VDEC 解码出的帧会自动流入 VPSS，从而触发后续获取帧、AI 推理和编码转发等动作。
    (void)memset_s(&src_chn, sizeof(src_chn), 0, sizeof(src_chn));
    (void)memset_s(&dst_chn, sizeof(dst_chn), 0, sizeof(dst_chn));
    src_chn.mod_id = OT_ID_VDEC;
    src_chn.dev_id = 0;
    src_chn.chn_id = g_mpp_decode_ctx.vdec_chn;
    dst_chn.mod_id = OT_ID_VPSS;
    dst_chn.dev_id = g_mpp_decode_ctx.vpss_grp;
    dst_chn.chn_id = 0;
    ret = ss_mpi_sys_bind(&src_chn, &dst_chn);
    fprintf(stderr, "[mpp-dec] bind VDEC->VPSS ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
        goto fail;
    g_mpp_decode_ctx.bound = 1;
    g_mpp_decode_ctx.enabled = 1;
    return TD_SUCCESS;

fail:
    mpp_decoder_deinit();
    return ret;
}

// 初始化视频处理硬件链路的总入口。
// 它负责决定是否开启 VENC、MPP 解码器和推理模块，并把源视频的分辨率和 FPS 确定下来，
// 作为后续所有编码/显示/AI 推理的统一基础配置。
/*
 * @brief 初始化整个视频硬件链路，并按需启动 VENC、VDEC、VPSS 和 YOLO 推理模块。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int video_pipeline_initialize_hardware(int width, int height, int hw_decoder,
                                       enum AVCodecID codec_id, AVRational source_fps,
                                       int decode_only, int *output_fps)
{
    if (!output_fps)
        return -1;

    const ot_payload_type mpp_type = codec_id == AV_CODEC_ID_H264 ? OT_PT_H264 : OT_PT_H265;
    // 统一初始化顺序：先准备 VENC/VB，再创建 VDEC->VPSS 解码链，最后启动 AI 推理。
    // 这样 VPSS 可以复用已经建立的 VENC VB pool，避免多个模块各自申请不兼容的图像 buffer。
    if (!decode_only &&
        video_pipeline_platform_init_venc_system(width, height, hw_decoder, mpp_type) != TD_SUCCESS)
    {
        fprintf(stderr, "VENC system init failed\n");
        return -1;
    }
    if (!decode_only &&
        mpp_decoder_init(width, height, mpp_type,
                         video_pipeline_platform_get_venc_vb_pool()) != TD_SUCCESS)
    {
        fprintf(stderr, "MPP decoder init failed\n");
        return -1;
    }
    if (!decode_only)
        (void)video_pipeline_platform_infer_init();

    // 保存源视频参数，并将无效 FPS 归一化为 25；后续码率控制、GOP 和推理节流都会使用这个值。
    video_pipeline_platform_set_source(width, height, source_fps);
    AVRational fps = video_pipeline_platform_get_source_fps();
    if (fps.num <= 0 || fps.den <= 0)
        fps = (AVRational){25, 1};
    video_pipeline_platform_set_source(width, height, fps);
    if (*output_fps == 0)
        *output_fps = (int)video_pipeline_platform_get_rc_fps();
    else
    {
        fps = (AVRational){*output_fps, 1};
        video_pipeline_platform_set_source(width, height, fps);
    }
    if (video_pipeline_platform_encoder_ready())
        // 重新初始化前先释放旧编码器，避免通道、VB pool 和 SPS/PPS 状态残留到下一次输入流。
        video_pipeline_platform_free_encoder();
    if (!decode_only &&
        video_pipeline_platform_open_encoder(codec_id,
                                              video_pipeline_platform_get_source_fps()) != 0)
    {
        fprintf(stderr, "Cannot open encoder\n");
        return -1;
    }
    return 0;
}

/*
 * @brief 发送 VDEC EOS、停止解码链路并释放编码器与推理资源。
 */
void video_pipeline_cleanup_hardware()
{
    if (g_mpp_decode_ctx.enabled)
    {
        ot_vdec_stream eos_stream;
        (void)memset_s(&eos_stream, sizeof(eos_stream), 0, sizeof(eos_stream));
        eos_stream.end_of_frame = TD_TRUE;
        eos_stream.end_of_stream = TD_TRUE;
        eos_stream.need_display = TD_TRUE;
        // 发送 EOS 通知 VDEC 不再等待新的码流，然后再按逆序销毁 VPSS/VDEC 资源。
        (void)ss_mpi_vdec_send_stream(g_mpp_decode_ctx.vdec_chn, &eos_stream, 100);
        mpp_decoder_deinit();
    }
    video_pipeline_platform_infer_deinit();
    video_pipeline_platform_free_encoder();
}

/**
 * @brief 分配指定尺寸的 NV21 AVFrame 及其图像缓冲区。
 * @param width 图像尺寸，单位为像素。
 * @param height 图像尺寸，单位为像素。
 * @return 新建 AVFrame；失败返回 NULL。调用者使用 av_frame_free 释放。
 */
static AVFrame *yolov8_alloc_nv21_frame(int width, int height)
{
    AVFrame *frame = av_frame_alloc();
    if (!frame)
        return NULL;
    frame->format = AV_PIX_FMT_NV21;
    frame->width = width;
    frame->height = height;
    if (av_frame_get_buffer(frame, 32) < 0)
        av_frame_free(&frame);
    return frame;
}

// YOLOv8 推理工作线程：循环等待待处理帧，并在后台完成推理和后处理。
// 采用双缓冲帧对象的原因是避免线程之间抢占同一块图像内存，同时可以允许新帧持续进入，
// 让 AI 推理和网络/编码线程尽量解耦，提高链路吞吐和稳定性。
/**
 * @brief YOLOv8 推理工作线程：循环等待待处理帧，并在后台完成推理和后处理。
 * @param arg 回调上下文指针；不转移对象所有权。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static void *yolov8_infer_worker_thread(void *arg)
{
    YoloV8InferWorker *worker = static_cast<YoloV8InferWorker *>(arg);
    if (video_pipeline_platform_set_acl_device() != 0)
    {
        fprintf(stderr, "[relay] inference worker set ACL device failed\n");
        return NULL;
    }
    fprintf(stderr, "[relay] inference worker ACL device context ready\n");

    while (1)
    {
        pthread_mutex_lock(&worker->mutex);
        // 条件变量只负责唤醒，真正的 pending/stop 状态必须在锁内再次检查，防止虚假唤醒造成空指针处理。
        while (!worker->pending && !worker->stop)
            pthread_cond_wait(&worker->cond, &worker->mutex);
        if (worker->stop)
        {
            pthread_mutex_unlock(&worker->mutex);
            break;
        }
        AVFrame *frame = worker->work_frame;
        // 交换 work/pending 两个缓冲：主线程随后可以写入新的 pending_frame，推理线程继续独占 work_frame。
        worker->work_frame = worker->pending_frame;
        worker->pending_frame = frame;
        frame = worker->work_frame;
        worker->pending = 0;
        pthread_mutex_unlock(&worker->mutex);

        const uint64_t start_ms = now_ms();
        // 推理和后处理在工作线程中连续执行，避免主线程在模型计算期间阻塞 RTSP 解码和编码发送。
        if (video_pipeline_platform_run_inference(frame) == 0)
            video_pipeline_platform_postprocess_and_draw(frame);
        const uint64_t end_ms = now_ms();
        video_pipeline_platform_record_inference(
            end_ms >= start_ms ? end_ms - start_ms : 0);
    }

    if (video_pipeline_platform_reset_acl_device() != 0)
        fprintf(stderr, "[relay] inference worker reset ACL device failed\n");
    return NULL;
}

// 启动推理工作线程前，需要准备双缓冲帧、互斥锁和条件变量，确保后台推理和前端提交帧之间
// 可以正确同步，避免 race condition 或内存复用导致的图像污染。
/*
 * @brief 初始化 YOLO 推理工作线程及其双缓冲 AVFrame。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_infer_worker_start(YoloV8InferWorker *worker, int width, int height)
{
    if (!worker)
        return -1;
    memset(worker, 0, sizeof(*worker));
    if (!video_pipeline_platform_inference_enabled())
        return 0;
    // 两个 AVFrame 都是 NV21 格式：一个供推理线程读取，一个供提交线程写入。
    // av_frame_get_buffer() 会按 FFmpeg 的对齐要求分配 Y/UV 平面，后续提交时只复制有效宽度。
    if (pthread_mutex_init(&worker->mutex, NULL) != 0)
        return -1;
    if (pthread_cond_init(&worker->cond, NULL) != 0)
    {
        pthread_mutex_destroy(&worker->mutex);
        return -1;
    }
    worker->work_frame = yolov8_alloc_nv21_frame(width, height);
    worker->pending_frame = yolov8_alloc_nv21_frame(width, height);
    if (!worker->work_frame || !worker->pending_frame ||
        pthread_create(&worker->thread, NULL, yolov8_infer_worker_thread, worker) != 0)
    {
        av_frame_free(&worker->work_frame);
        av_frame_free(&worker->pending_frame);
        pthread_cond_destroy(&worker->cond);
        pthread_mutex_destroy(&worker->mutex);
        return -1;
    }
    worker->started = 1;
    // started 置 1 后，调用方才允许通过 yolov8_infer_worker_submit() 投递新帧。
    return 0;
}

// 提交新帧给推理线程时，先做参数校验，再复制 Y 分量和 UV 分量到备用缓冲区。
// 这里使用 memcpy 复制整帧图像是为了隔离实时帧和后台推理帧，保证主线程继续处理下一帧时不会破坏正在推理的数据。
/**
 * @brief 提交新帧给推理线程时，先做参数校验，再复制 Y 分量和 UV 分量到备用缓冲区。
 * @param worker 异步 YOLO 工作线程上下文，调用方负责启动与停止配对。
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int yolov8_infer_worker_submit(YoloV8InferWorker *worker, const AVFrame *frame)
{
    if (!worker || !worker->started || !frame || !worker->pending_frame ||
        frame->width != worker->pending_frame->width ||
        frame->height != worker->pending_frame->height ||
        frame->format != AV_PIX_FMT_NV21)
    {
        return -1;
    }
    pthread_mutex_lock(&worker->mutex);
    if (worker->pending)
        // pending 仍为 1 表示上一帧还没开始处理；以最新帧替换旧帧，优先保证实时性而不是处理历史积压。
        worker->replaced++;
    for (int y = 0; y < frame->height; ++y)
    {
        memcpy(worker->pending_frame->data[0] + y * worker->pending_frame->linesize[0],
               frame->data[0] + y * frame->linesize[0], (size_t)frame->width);
    }
    for (int y = 0; y < frame->height / 2; ++y)
    {
        memcpy(worker->pending_frame->data[1] + y * worker->pending_frame->linesize[1],
               frame->data[1] + y * frame->linesize[1], (size_t)frame->width);
    }
    worker->pending = 1;
    worker->submitted++;
    // signal 唤醒推理线程；解锁后推理线程才会取得 mutex 并交换缓冲区。
    pthread_cond_signal(&worker->cond);
    pthread_mutex_unlock(&worker->mutex);
    return 0;
}

/*
 * @brief 停止 YOLO 推理工作线程，并释放双缓冲帧和同步对象。
 */
void yolov8_infer_worker_stop(YoloV8InferWorker *worker)
{
    // 锁内发出停止信号并唤醒工作线程，join 完成后才释放双缓冲 AVFrame 和同步对象，避免推理线程访问失效帧。
    if (!worker || !worker->started)
        return;
    pthread_mutex_lock(&worker->mutex);
    worker->stop = 1;
    pthread_cond_signal(&worker->cond);
    pthread_mutex_unlock(&worker->mutex);
    pthread_join(worker->thread, NULL);
    fprintf(stderr, "[relay] inference worker submitted=%llu replaced=%llu\n",
            (unsigned long long)worker->submitted,
            (unsigned long long)worker->replaced);
    av_frame_free(&worker->work_frame);
    av_frame_free(&worker->pending_frame);
    pthread_cond_destroy(&worker->cond);
    pthread_mutex_destroy(&worker->mutex);
    worker->started = 0;
}

/*
 * @brief 按时间间隔调度一次 YOLO 推理，可选择提交到后台推理线程。
 */
void yolov8_infer_frame(AVFrame *frame, YoloV8InferWorker *worker,
                        int infer_interval_ms, uint64_t *next_inference_ms)
{
    // 按下一次推理时刻限制提交频率；
    // 有后台线程时复制到待处理帧，否则同步执行推理；
    // 最后推进调度时刻。
    if (!frame || !video_pipeline_platform_inference_enabled())
        return;

    const uint64_t current_ms = now_ms();
    if (infer_interval_ms > 0 && next_inference_ms &&
        current_ms < *next_inference_ms)
        return;
    if (next_inference_ms)
        *next_inference_ms = current_ms + infer_interval_ms;

    if (worker && worker->started)
    {
        (void)yolov8_infer_worker_submit(worker, frame);
        return;
    }

    if (video_pipeline_platform_run_inference(frame) == 0)
        video_pipeline_platform_postprocess_and_draw(frame);
    const uint64_t end_ms = now_ms();
    video_pipeline_platform_record_inference(
        end_ms >= current_ms ? end_ms - current_ms : 0);
}
/** @brief 编码统计窗口长度，单位为毫秒。 */
static const uint64_t kH264StatsIntervalMs = 5000;
/** @brief H.264 RTP 编码最大码率，单位为 kbps。 */
static const td_u32 kRtpH264MaxBitRateKbps = 2304;
/** @brief H.265 RTP 编码最大码率，单位为 kbps。 */
static const td_u32 kRtpH265MaxBitRateKbps = 2048;
/** @brief 是否对 H.264 使用固定码率控制。 */
static const td_bool kRtpH264UseCbr = TD_FALSE;
/** @brief H.264 固定码率目标，单位为 kbps。 */
static const td_u32 kRtpH264CbrBitRateKbps = 1800;

/**
 * @brief 判断 FFmpeg 像素格式是否为 YUV420P 或 YUVJ420P。
 * @param fmt FFmpeg AVPixelFormat 的整数值。
 * @return 返回 (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P)。
 */
static int is_planar_420_format(int fmt)
{
    return (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P);
}

// 终端输出目标固定为 25 FPS，实际吞吐由独立的窗口统计显示。
/*
 * @brief 获取固定的终端编码目标帧率。
 * @return 25 FPS。
 */
td_u32 yolov8_get_rc_fps(void)
{
    // This terminal profile requires a stable 25 fps encoder target regardless
    // of a missing or rounded RTSP average_frame_rate value.
    return 25;
}

// 统计一段时间内的 H.264 访问单元输出情况，用于观察编码速率和关键帧频率。
// 这个统计并不改变数据流本身，而是为了诊断带宽、关键帧间隔和 RTP 发送压力，
// 属于运行时诊断信息，不影响主业务路径。
/**
 * @brief 统计一段时间内的 H.264 访问单元输出情况，用于观察编码速率和关键帧频率。
 * @param bytes SPI 发送、接收或待格式化的字节序列。
 * @param is_idr 开关或状态标志；true 启用或满足对应条件，false 关闭或不满足。
 */
static void h264_note_access_unit(size_t bytes, td_bool is_idr)
{
    // 按统计窗口累计 AU 数、字节数和 IDR 数，记录最大访问单元及 RTP 队列情况；
    // 窗口到期后打印速率并复位本窗口统计。
    const uint64_t current_ms = now_ms();
    if (g_h264_stats.window_start_ms == 0)
        g_h264_stats.window_start_ms = current_ms;

    ++g_h264_stats.frame_count;
    g_h264_stats.encoded_bytes += bytes;
    if (is_idr)
        ++g_h264_stats.idr_count;
    if (bytes > g_h264_stats.max_au_bytes)
        g_h264_stats.max_au_bytes = bytes;

    const uint64_t elapsed_ms = current_ms - g_h264_stats.window_start_ms;
    if (elapsed_ms < kH264StatsIntervalMs)
        return;

    const uint64_t average_kbps = elapsed_ms > 0
                                          ? (g_h264_stats.encoded_bytes * 8ULL) / elapsed_ms
                                          : 0;
    fprintf(stderr,
            "[yolov8][venc] stats: fps=%.1f target=25 frames=%llu idr=%llu avg=%llu kbps max_au=%zu "
            "rtp_queue_hwm=%zu overflows=%llu\n",
            elapsed_ms ? g_h264_stats.frame_count * 1000.0 / elapsed_ms : 0.0,
            (unsigned long long)g_h264_stats.frame_count,
            (unsigned long long)g_h264_stats.idr_count,
            (unsigned long long)average_kbps,
            g_h264_stats.max_au_bytes,
            g_h264_stats.rtp_queue_high_water,
            (unsigned long long)g_h264_stats.rtp_queue_overflow_count);

    g_h264_stats.window_start_ms = current_ms;
    g_h264_stats.frame_count = 0;
    g_h264_stats.idr_count = 0;
    g_h264_stats.encoded_bytes = 0;
    g_h264_stats.max_au_bytes = 0;
    g_h264_stats.rtp_queue_high_water = 0;
    g_h264_stats.rtp_queue_overflow_count = 0;
}

/*
 * @brief 向已打开的编码跟踪文件写入格式化诊断信息。
 */
static void venc_trace_log(const char *fmt, ...);

// 释放一个待处理的 VENC 缓冲块。
// 这些块用于存放编码器输出后的数据，若队列过满或编码链路退出，
// 必须主动回收它们，避免持有的 VB block 和映射地址逐渐累积，造成内存泄漏或缓冲池耗尽。
/**
 * @brief 释放一个待处理的 VENC 缓冲块。
 */
static void venc_release_one_pending_block(void)
{
    // 取出最早的待回收 VB 映射，先解除虚拟映射再释放 block，并前移剩余项；
    // 用于避免编码器尚未消费时提前归还输入帧。
    if (g_yolov8_ctx.pending_vb_count == 0)
        return;
    ot_vb_blk blk = g_yolov8_ctx.pending_vb_blk[0];
    td_u8 *virt = g_yolov8_ctx.pending_vb_virt[0];
    for (td_u32 i = 1; i < g_yolov8_ctx.pending_vb_count; ++i)
    {
        g_yolov8_ctx.pending_vb_blk[i - 1] = g_yolov8_ctx.pending_vb_blk[i];
        g_yolov8_ctx.pending_vb_virt[i - 1] = g_yolov8_ctx.pending_vb_virt[i];
    }
    g_yolov8_ctx.pending_vb_count--;
    if (virt)
    {
        (void)ss_mpi_sys_munmap(virt, g_yolov8_ctx.venc_vb_blk_size);
    }
    if (blk != OT_VB_INVALID_HANDLE)
    {
        (void)ss_mpi_vb_release_blk(blk);
    }
}

// 释放所有待处理的 VENC 块，常用于退出编码器或重置路径前的清理。
// 这里不做复杂判断，直接循环回收，是因为这些块都属于同一套队列管理，
// 只要按顺序释放即可保证资源回收完整。
/**
 * @brief 释放所有待处理的 VENC 块，常用于退出编码器或重置路径前的清理。
 */
static void venc_release_all_pending_blocks(void)
{
    while (g_yolov8_ctx.pending_vb_count > 0)
    {
        venc_release_one_pending_block();
    }
}

// 把新增编码输出的 VB block 放入待处理队列。
// 这是典型的“先进先出 + 溢出淘汰”设计：当缓存队列满时，优先释放最旧的块，
// 以保证新编码结果有可写的缓冲，不至于因为队列卡住而把后续帧全部停掉。
/**
 * @brief 把新增编码输出的 VB block 放入待处理队列。
 * @param blk 已申请的 VB block 句柄，入队后按编码消费进度释放。
 * @param virt VB block 的已映射虚拟地址。
 */
static void venc_queue_pending_block(ot_vb_blk blk, td_u8 *virt)
{
    if (g_yolov8_ctx.pending_vb_count >= kYolov8VencPendingBlockMax)
    {
        venc_trace_log("[yolov8][trace] pending queue full, release oldest\n");
        venc_release_one_pending_block();
    }
    g_yolov8_ctx.pending_vb_blk[g_yolov8_ctx.pending_vb_count] = blk;
    g_yolov8_ctx.pending_vb_virt[g_yolov8_ctx.pending_vb_count] = virt;
    g_yolov8_ctx.pending_vb_count++;
}

// 释放 YOLOv8 编码器资源，包括关闭跟踪日志、停止编码通道、回收 buffer 和退出系统状态。
// 这个过程要和编码线程、RTP 发送线程、推理线程一起配合，否则可能出现线程还在访问 buffer、
// 但底层 VB 泳道已销毁的情况。
/*
 * @brief 停止 VENC、释放待处理 VB block、销毁 VB pool 并清理编码状态。
 */
void yolov8_free_encoder(void)
{
    // 停止并销毁 VENC 后清空仍挂起的输入 VB block，再销毁自有池及关闭 dump/trace；
    // 按所有权标志避免释放外部共享资源。
    video_pipeline_platform_set_venc_ready(false);
    if (g_yolov8_ctx.dump_fp)
    {
        fclose(g_yolov8_ctx.dump_fp);
        g_yolov8_ctx.dump_fp = NULL;
    }
    if (g_yolov8_ctx.trace_fp)
    {
        fclose(g_yolov8_ctx.trace_fp);
        g_yolov8_ctx.trace_fp = NULL;
    }
    if (g_yolov8_ctx.venc_ready)
    {
        (void)ss_mpi_venc_stop_chn(g_yolov8_ctx.venc_chn);
        (void)ss_mpi_venc_destroy_chn(g_yolov8_ctx.venc_chn);
        g_yolov8_ctx.venc_ready = 0;
    }
    venc_release_all_pending_blocks();
    g_yolov8_ctx.venc_buf_size = 0;
    g_yolov8_ctx.venc_stride = 0;
    if (g_yolov8_ctx.venc_sys_inited && g_yolov8_ctx.venc_vb_pool != OT_VB_INVALID_POOL_ID)
    {
        (void)ss_mpi_vb_destroy_pool(g_yolov8_ctx.venc_vb_pool);
        g_yolov8_ctx.venc_vb_pool = OT_VB_INVALID_POOL_ID;
    }
    if (g_yolov8_ctx.venc_sys_inited)
    {
        (void)ss_mpi_sys_exit();
    }
    if (g_yolov8_ctx.venc_sys_inited && g_yolov8_ctx.venc_vb_owned)
    {
        (void)ss_mpi_vb_exit();
    }
    g_yolov8_ctx.venc_sys_inited = 0;
    g_yolov8_ctx.venc_vb_owned = 0;
    g_yolov8_ctx.enc_ready = 0;
    g_yolov8_ctx.encode_pts = 0;
    g_yolov8_ctx.pending_vb_count = 0;
    {
        std::lock_guard<std::mutex> lock(g_h264_parameter_set_mutex);
        g_h264_sps_annexb.clear();
        g_h264_pps_annexb.clear();
        g_h265_vps_annexb.clear();
        g_h265_sps_annexb.clear();
        g_h265_pps_annexb.clear();
    }
}

// 检查一个 VENC 包是否为关键帧（IDR/I 帧）。
// 关键帧在 RTSP/RTP 发送链路中非常重要，因为它能让接收端重建新的解码参考，
// 所以很多逻辑都会在关键帧附近做重置、补帧或热点更新。
/**
 * @brief 检查一个 VENC 包是否为关键帧（IDR/I 帧）。
 * @param pack SDK 编码包描述或包含多个 pack 的编码输出流。
 * @return 满足上述帧类型或数据校验条件时返回 TD_TRUE，否则返回 TD_FALSE。
 */
static td_bool venc_packet_is_key(const ot_venc_pack *pack)
{
    // 按当前编码器 payload 类型识别 H.264 或 H.265 的关键 NAL；
    // 不把两类编码的枚举值混用。
    if (!pack)
        return TD_FALSE;
    if (g_yolov8_ctx.venc_payload == OT_PT_H264)
    {
        return (pack->data_type.h264_type == OT_VENC_H264_NALU_IDR_SLICE ||
                pack->data_type.h264_type == OT_VENC_H264_NALU_I_SLICE)
                   ? TD_TRUE
                   : TD_FALSE;
    }
    if (g_yolov8_ctx.venc_payload == OT_PT_H265)
        return (pack->data_type.h265_type == OT_VENC_H265_NALU_I_SLICE ||
                (pack->data_type.h265_type >= 16 && pack->data_type.h265_type <= 23))
                   ? TD_TRUE : TD_FALSE;
    return TD_FALSE;
}

/**
 * @brief 根据编码包 NAL 类型判断是否为 IDR。
 * @param pack SDK 编码包描述或包含多个 pack 的编码输出流。
 * @return 满足上述帧类型或数据校验条件时返回 TD_TRUE，否则返回 TD_FALSE。
 */
static td_bool venc_packet_is_idr(const ot_venc_pack *pack)
{
    if (!pack)
        return TD_FALSE;
    if (g_yolov8_ctx.venc_payload == OT_PT_H264)
        return pack->data_type.h264_type == OT_VENC_H264_NALU_IDR_SLICE ? TD_TRUE : TD_FALSE;
    if (g_yolov8_ctx.venc_payload == OT_PT_H265)
        return pack->data_type.h265_type == OT_VENC_H265_NALU_IDR_SLICE ? TD_TRUE : TD_FALSE;
    return TD_FALSE;
}

/**
 * @brief 扫描编码负载并识别 H.264/H.265 的 IDR NAL。
 * @param payload 输入数据；可访问范围由对应长度参数限定。
 * @param payload_size 对应数据区的有效长度，单位为字节。
 * @return 满足上述帧类型或数据校验条件时返回 TD_TRUE，否则返回 TD_FALSE。
 */
static td_bool venc_payload_is_idr(const td_u8 *payload, size_t payload_size)
{
    // 跳过可选 Annex B 起始码后检查 NAL 头；
    // H.264 匹配类型 5，H.265 匹配 16~23 的随机接入范围，因此这里的 IDR 判定包含更宽的 IRAP。
    size_t offset = 0;
    if (!payload || payload_size == 0)
        return TD_FALSE;
    if (payload_size >= 4 && payload[0] == 0x00 && payload[1] == 0x00 &&
        payload[2] == 0x00 && payload[3] == 0x01)
        offset = 4;
    else if (payload_size >= 3 && payload[0] == 0x00 && payload[1] == 0x00 && payload[2] == 0x01)
        offset = 3;
    if (offset >= payload_size)
        return TD_FALSE;
    if (g_yolov8_ctx.venc_payload == OT_PT_H264)
        return (payload[offset] & 0x1F) == 5 ? TD_TRUE : TD_FALSE;
    if (g_yolov8_ctx.venc_payload == OT_PT_H265 && offset + 1 < payload_size)
        return (((payload[offset] >> 1) & 0x3F) >= 16 &&
                ((payload[offset] >> 1) & 0x3F) <= 23) ? TD_TRUE : TD_FALSE;
    return TD_FALSE;
}

// 把编码链路的诊断日志写到 trace 文件中，便于排查编码异常、NALU 类型和队列状态。
// 这些日志不影响网络流量本身，但在调试时非常关键，因为高层业务看不到底层 VB 与 NALU 的细节。
/**
 * @brief 向已打开的编码跟踪文件写入格式化诊断信息。
 * @param fmt printf 风格格式串，变参须与占位符类型一致。
 */
static void venc_trace_log(const char *fmt, ...)
{
    FILE *trace = g_yolov8_ctx.trace_fp;
    va_list args;
    if (!trace || !fmt)
        return;
    va_start(args, fmt);
    vfprintf(trace, fmt, args);
    va_end(args);
    fflush(trace);
}

// 判断某个 VENC 包是否应该被忽略，如 SEI 之类的辅助 NALU。
// 这类包不承载真实图像，若直接塞进 RTP 流可能造成接收端解码不稳定，
// 因此编码链路中经常会过滤掉这类辅助数据。
/**
 * @brief 判断某个 VENC 包是否应该被忽略，如 SEI 之类的辅助 NALU。
 * @param pack SDK 编码包描述或包含多个 pack 的编码输出流。
 * @return 满足上述帧类型或数据校验条件时返回 TD_TRUE，否则返回 TD_FALSE。
 */
static td_bool venc_packet_should_skip(const ot_venc_pack *pack)
{
    if (!pack)
        return TD_TRUE;
    if (g_yolov8_ctx.venc_payload == OT_PT_H264)
    {
        return (pack->data_type.h264_type == OT_VENC_H264_NALU_SEI) ? TD_TRUE : TD_FALSE;
    }
    if (g_yolov8_ctx.venc_payload == OT_PT_H265)
    {
        return (pack->data_type.h265_type == OT_VENC_H265_NALU_SEI) ? TD_TRUE : TD_FALSE;
    }
    return TD_FALSE;
}

// 获取 VENC 包的有效负载大小，如果包为空、地址为空或长度小于等于偏移量，则返回 0
/**
 * @brief 获取 VENC 包的有效负载大小，如果包为空、地址为空或长度小于等于偏移量，则返回 0
 * @param pack SDK 编码包描述或包含多个 pack 的编码输出流。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static size_t venc_packet_payload_size(const ot_venc_pack *pack)
{
    if (!pack || !pack->addr || pack->len <= pack->offset)
        return 0;
    return (size_t)(pack->len - pack->offset);
}

// 检查给定数据是否以 Annex B 起始码（0x000001 或 0x00000001）开头，如果数据为空或长度小于 3，则返回 false
/**
 * @brief 检查给定数据是否以 Annex B 起始码（0x000001 或 0x00000001）开头，如果数据为空或长度小于 3，则返回 false
 * @param data 输入数据；可访问范围由对应长度参数限定。
 * @param len 对应数据区的有效长度，单位为字节。
 * @return 满足上述帧类型或数据校验条件时返回 TD_TRUE，否则返回 TD_FALSE。
 */
static td_bool venc_has_annexb_start_code(const td_u8 *data, size_t len)
{
    if (!data || len < 3)
        return TD_FALSE;
    if (len >= 4 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x01)
        return TD_TRUE;
    if (data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01)
        return TD_TRUE;
    return TD_FALSE;
}

// 缓存 H.264 的 SPS/PPS 参数集，便于后续继续生成 Annex B 格式的 RTP 数据。
// SPS/PPS 这类参数集是 H.264 解码器重建流上下文的基础；如果缺失，接收端可能无法正确初始化解码器，
// 因此在编码过程中需要额外保留并在需要时重新发出。
/**
 * @brief 缓存 H.264 的 SPS/PPS 参数集，便于后续继续生成 Annex B 格式的 RTP 数据。
 * @param pack SDK 编码包描述或包含多个 pack 的编码输出流。
 * @param payload 输入数据；可访问范围由对应长度参数限定。
 * @param payload_size 对应数据区的有效长度，单位为字节。
 * @param has_start_code 输入负载是否已经包含 Annex B 起始码。
 */
static void venc_cache_parameter_set(const ot_venc_pack *pack, const td_u8 *payload,
                                     size_t payload_size, td_bool has_start_code)
{
    // 按 pack 类型和实际负载识别 VPS/SPS/PPS，必要时补 Annex B 起始码；
    // 缓存更新受参数集 mutex 保护。
    if (!pack || !payload || payload_size == 0)
        return;

    std::vector<uint8_t> parameter_set;
    if (!has_start_code)
    {
        static const uint8_t start_code[4] = {0x00, 0x00, 0x00, 0x01};
        parameter_set.insert(parameter_set.end(), start_code, start_code + sizeof(start_code));
    }
    parameter_set.insert(parameter_set.end(), payload, payload + payload_size);

    std::lock_guard<std::mutex> lock(g_h264_parameter_set_mutex);
    if (g_yolov8_ctx.venc_payload == OT_PT_H264) {
        if (pack->data_type.h264_type == OT_VENC_H264_NALU_SPS)
            g_h264_sps_annexb.swap(parameter_set);
        else if (pack->data_type.h264_type == OT_VENC_H264_NALU_PPS)
            g_h264_pps_annexb.swap(parameter_set);
    } else if (g_yolov8_ctx.venc_payload == OT_PT_H265) {
        if (pack->data_type.h265_type == OT_VENC_H265_NALU_VPS)
            g_h265_vps_annexb.swap(parameter_set);
        else if (pack->data_type.h265_type == OT_VENC_H265_NALU_SPS)
            g_h265_sps_annexb.swap(parameter_set);
        else if (pack->data_type.h265_type == OT_VENC_H265_NALU_PPS)
            g_h265_pps_annexb.swap(parameter_set);
    }
}

// 检查无 Annex-B 起始码的 pack 是否仍然是当前编码格式的原始 NAL。
/**
 * @brief 检查无 Annex-B 起始码的 pack 是否仍然是当前编码格式的原始 NAL。
 * @param pack SDK 编码包描述或包含多个 pack 的编码输出流。
 * @param payload 输入数据；可访问范围由对应长度参数限定。
 * @param payload_size 对应数据区的有效长度，单位为字节。
 * @return 满足上述帧类型或数据校验条件时返回 TD_TRUE，否则返回 TD_FALSE。
 */
static td_bool venc_payload_matches_type(const ot_venc_pack *pack, const td_u8 *payload,
                                         size_t payload_size)
{
    // 把 SDK pack 声明的类型与数据中的实际 NAL 类型比较；
    // 先检查最小头长度，避免把错误 offset 产生的数据当成正常负载。
    if (!pack || !payload || payload_size == 0)
        return TD_FALSE;
    if (g_yolov8_ctx.venc_payload == OT_PT_H264) {
        const td_u8 nal_type = payload[0] & 0x1F;
        return nal_type == (td_u8)pack->data_type.h264_type ? TD_TRUE : TD_FALSE;
    }
    if (g_yolov8_ctx.venc_payload == OT_PT_H265 && payload_size >= 2) {
        const td_u8 nal_type = (payload[0] >> 1) & 0x3F;
        const td_u8 pack_type = (td_u8)pack->data_type.h265_type;
        if (pack_type == OT_VENC_H265_NALU_VPS || pack_type == OT_VENC_H265_NALU_SPS ||
            pack_type == OT_VENC_H265_NALU_PPS || pack_type == OT_VENC_H265_NALU_SEI)
            return nal_type == pack_type ? TD_TRUE : TD_FALSE;
        return (pack_type == OT_VENC_H265_NALU_B_SLICE ||
                pack_type == OT_VENC_H265_NALU_P_SLICE ||
                pack_type == OT_VENC_H265_NALU_I_SLICE ||
                pack_type == OT_VENC_H265_NALU_IDR_SLICE) && nal_type <= 31
                   ? TD_TRUE
                   : TD_FALSE;
    }
    return TD_FALSE;
}

// 将 VENC 包的有效负载附加到访问单元（AU）缓冲区中，如果包为空、缓冲区为空或关键帧标志为空，则返回 -1；如果有效负载大小为 0，则返回 0；如果有效负载没有起始码且不符合 H.264 类型，则丢弃该包并返回 0；否则，将起始码（如果需要）和有效负载附加到 AU 缓冲区，并根据包是否为关键帧更新关键帧标志
/**
 * @brief 将 VENC 包的有效负载附加到访问单元（AU）缓冲区中，如果包为空、缓冲区为空或关键帧标志为空，则返回 -1；如果有效负载大小为 0，则返回 0；如果有效负载没有起始码且不符合 H.264 类型，则丢弃该包并返回 0；否则，将起始码（如果需要）和有效负载附加到 AU 缓冲区，并根据包是否为关键帧更新关键帧标志
 * @param pack SDK 编码包描述或包含多个 pack 的编码输出流。
 * @param au_buf 累积一个完整访问单元的 Annex B 数据缓冲区。
 * @param au_has_key 输出当前访问单元是否含 IDR 或关键帧。
 * @param au_has_idr 输出当前访问单元是否含 IDR 或关键帧。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int venc_append_pack_to_au(const ot_venc_pack *pack, std::vector<td_u8> *au_buf,
                                  td_bool *au_has_key, td_bool *au_has_idr)
{
    // 检查 pack 的地址、长度和偏移，按实际负载长度追加到访问单元；
    // 遇到类型矛盾标记码流损坏，并同步累计关键帧/IDR 状态。
    size_t payload_size;
    td_u8 *payload;
    td_bool has_start_code;
    td_bool looks_like_raw_nal;
    td_u8 start_code[4] = {0x00, 0x00, 0x00, 0x01};
    if (!pack || !au_buf || !au_has_key || !au_has_idr)
        return -1;
    payload_size = venc_packet_payload_size(pack);
    if (payload_size == 0)
        return 0;
    payload = pack->addr + pack->offset;
    has_start_code = venc_has_annexb_start_code(payload, payload_size);
    looks_like_raw_nal = (!has_start_code && venc_payload_matches_type(pack, payload, payload_size)) ? TD_TRUE : TD_FALSE;
    if (!has_start_code && !looks_like_raw_nal)
    {
        const unsigned pack_type = g_yolov8_ctx.venc_payload == OT_PT_H264
                                       ? (unsigned)pack->data_type.h264_type
                                       : (unsigned)pack->data_type.h265_type;
        venc_trace_log("[yolov8][trace] drop suspicious %s pack type=%u len=%u offset=%u first=%02x %02x %02x %02x\n",
                       g_yolov8_ctx.venc_payload == OT_PT_H264 ? "h264" : "h265",
                       pack_type, pack->len, pack->offset,
                       payload_size > 0 ? payload[0] : 0,
                       payload_size > 1 ? payload[1] : 0,
                       payload_size > 2 ? payload[2] : 0,
                       payload_size > 3 ? payload[3] : 0);
        return 0;
    }
    venc_cache_parameter_set(pack, payload, payload_size, has_start_code);
    if (!has_start_code)
    {
        au_buf->insert(au_buf->end(), start_code, start_code + sizeof(start_code));
    }
    au_buf->insert(au_buf->end(), payload, payload + payload_size);
    if (venc_packet_is_key(pack) || venc_payload_is_idr(payload, payload_size))
    {
        *au_has_key = TD_TRUE;
    }
    if (venc_packet_is_idr(pack) || venc_payload_is_idr(payload, payload_size))
    {
        *au_has_idr = TD_TRUE;
    }
    return 0;
}

/**
 * @brief 记录 VENC 输出流中每个 pack 的类型、长度和偏移。
 * @param stream SDK 编码包描述或包含多个 pack 的编码输出流。
 */
static void venc_trace_stream_once(const ot_venc_stream *stream)
{
    // 仅对前 6 个有效编码流遍历 pack，记录原始地址及 offset 后头部的类型、长度和一致性信息；
    // 日志写入由 venc_trace_log 检查文件状态。
    if (!stream || !stream->pack || g_yolov8_ctx.venc_trace_frames >= 6)
        return;
    for (td_u32 i = 0; i < stream->pack_cnt; ++i)
    {
        const ot_venc_pack *pack = &stream->pack[i];
        size_t payload_size = venc_packet_payload_size(pack);
        const td_u8 *raw = pack->addr;
        const td_u8 *payload = (payload_size > 0) ? (pack->addr + pack->offset) : NULL;
        unsigned h264_type = (unsigned)pack->data_type.h264_type;
        venc_trace_log(
            "[yolov8][venc] frame=%d pack=%u type=%u len=%u offset=%u payload=%zu frame_end=%d raw=%02x %02x %02x %02x payload=%02x %02x %02x %02x annexb=%d rawnal=%d\n",
            g_yolov8_ctx.venc_trace_frames, i, h264_type, pack->len, pack->offset,
            payload_size, pack->is_frame_end,
            raw ? raw[0] : 0, raw ? raw[1] : 0, raw ? raw[2] : 0, raw ? raw[3] : 0,
            payload ? payload[0] : 0, payload ? payload[1] : 0, payload ? payload[2] : 0, payload ? payload[3] : 0,
            payload ? venc_has_annexb_start_code(payload, payload_size) : 0,
            payload ? venc_payload_matches_type(pack, payload, payload_size) : 0);
    }
    g_yolov8_ctx.venc_trace_frames++;
}

/**
 * @brief 申请 VB block 并计算满足编码器要求的对齐物理地址。
 * @param blk_size 请求的 VB block 大小，单位为字节。
 * @param vb_base_phys 输出 VB 原始物理地址或满足编码器对齐约束的地址。
 * @param vb_aligned_phys 输出 VB 原始物理地址或满足编码器对齐约束的地址。
 * @return 申请的 VB block；失败返回 OT_VB_INVALID_HANDLE。
 */
static ot_vb_blk venc_get_aligned_vb_blk(td_u32 blk_size, td_phys_addr_t *vb_base_phys,
                                         td_phys_addr_t *vb_aligned_phys)
{
    // 从编码池申请略带对齐余量的 block，计算 UV 所需的对齐地址；
    // 句柄或物理地址无效时立即归还，避免留下不可用 block。
    ot_vb_blk blk = ss_mpi_vb_get_blk(g_yolov8_ctx.venc_vb_pool, blk_size, TD_NULL);
    td_phys_addr_t base_phys;
    td_phys_addr_t aligned_phys;
    if (blk == OT_VB_INVALID_HANDLE)
        return OT_VB_INVALID_HANDLE;
    base_phys = ss_mpi_vb_handle_to_phys_addr(blk);
    aligned_phys = OT_ALIGN_UP(base_phys, kYolov8VencUvAddrAlign);
    if (aligned_phys + g_yolov8_ctx.venc_buf_size > base_phys + g_yolov8_ctx.venc_vb_blk_size)
    {
        (void)ss_mpi_vb_release_blk(blk);
        return OT_VB_INVALID_HANDLE;
    }
    if (vb_base_phys)
        *vb_base_phys = base_phys;
    if (vb_aligned_phys)
        *vb_aligned_phys = aligned_phys;
    return blk;
}

/**
 * @brief 1) 先查询当前 VENC 通道是否有待消费的数据包。
 * @param drained 输出本次是否已成功取出并处理编码流。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
static int venc_drain_stream_once(td_bool *drained)
{
    ot_venc_stream stream;
    ot_venc_chn_status status;
    td_s32 ret;
    int rtsp_push_failed = 0;
    std::vector<td_u8> &au_buf = g_venc_au_buf;
    td_bool au_has_key = TD_FALSE;
    td_bool au_has_idr = TD_FALSE;
    td_u64 au_pts_us = 0;
    if (drained)
        *drained = TD_FALSE;
    memset_s(&stream, sizeof(stream), 0, sizeof(stream));
    // 1) 先查询当前 VENC 通道是否有待消费的数据包。
    //    这里的 cur_packs 表示编码器缓冲队列中待取流的 pack 数量；
    //    如果为 0，说明当前没有新的 H264 输出，直接返回，让上层继续处理下一帧。
    ret = ss_mpi_venc_query_status(g_yolov8_ctx.venc_chn, &status);
    venc_trace_log("[yolov8][trace] query_status ret=%#x cur_packs=%u\n", ret, status.cur_packs);
    if (ret != TD_SUCCESS)
        return ret;
    if (status.cur_packs == 0)
        return 0;

    try
    {
        g_venc_stream_packs.resize(status.cur_packs);
        if (g_venc_au_buf.capacity() == 0)
            g_venc_au_buf.reserve(4096);
    }
    catch (const std::bad_alloc &)
    {
        fprintf(stderr, "[yolov8][venc] reusable stream buffer allocation failed: packs=%u\n",
                status.cur_packs);
        return -1;
    }

    const size_t pack_bytes = sizeof(ot_venc_pack) * g_venc_stream_packs.size();
    (void)memset_s(g_venc_stream_packs.data(), pack_bytes, 0, pack_bytes);
    stream.pack_cnt = status.cur_packs;
    stream.pack = g_venc_stream_packs.data();
    // 2) 调用 ss_mpi_venc_get_stream 从 MPP VENC 通道拿出一批 pack。
    //    这些 pack 可能包括 SPS/PPS/SEI/I帧/P帧等多个 NALU，必须按 frame_end 进行组包。
    ret = ss_mpi_venc_get_stream(g_yolov8_ctx.venc_chn, &stream, 100);
    venc_trace_log("[yolov8][trace] get_stream ret=%#x pack_cnt=%u\n", ret, stream.pack_cnt);
    if (ret != TD_SUCCESS)
        return ret;
    venc_trace_stream_once(&stream);
    au_buf.clear();
    // 从 VENC 取出的 stream 是一个完整的 pack 数组；这里按“帧结束”进行重组，
    // 把多个 NALU 拼接成一个 AU（Access Unit），然后按需求发给本地 RTSP 和 RTP 发送链路。
    for (td_u32 i = 0; i < stream.pack_cnt; ++i)
    {
        ot_venc_pack *pack = &stream.pack[i];
        // 3) 过滤辅助 NALU，例如 SEI；这些数据不会直接影响图像解码，但如果直接透传会让 RTP 端收到大量无意义包。
        if (venc_packet_should_skip(pack))
        {
            venc_trace_log("[yolov8][trace] skip pack=%u type=%u\n", i, (unsigned)pack->data_type.h264_type);
            continue;
        }
        // 4) 将每个 pack 的有效负载追加到 AU 缓冲区中，并更新 au_has_key / au_has_idr 标志。
        //    这里还会缓存 SPS/PPS 参数集，防止后续 RTP 包缺少关键解码参数。
        if (venc_append_pack_to_au(pack, &au_buf, &au_has_key, &au_has_idr) != 0)
        {
            venc_trace_log("[yolov8][trace] venc_emit_packet failed pack=%u\n", i);
            continue;
        }
        if (au_buf.size() != 0 && au_pts_us == 0)
            au_pts_us = pack->pts;
        if (pack->is_frame_end)
        {
            if (!au_buf.empty())
            {
                // 5) 这里说明一个最关键的动作：一帧编码完成之后，才真正把 AU 交给 RTSP/RTP 推流线程处理。
                //    保证接收端收到的 H264 数据始终是完整的解码单元，并且在关键帧周围保持正确的同步。
                h264_note_access_unit(au_buf.size(), au_has_idr);
                // 只有在本地 RTSP 链路可用时才把编码后的 AU 送入推流逻辑；
                // 若 WiFi 未就绪，或本地 RTSP 通道已被关闭，则直接跳过本地推送，避免空循环和无效发送。
                if (g_yolov8_ctx.dump_fp)
                {
                    fwrite(au_buf.data(), 1, au_buf.size(), g_yolov8_ctx.dump_fp);
                    fflush(g_yolov8_ctx.dump_fp);
                }
                // 这两个 API 是输出链路的核心：
                // - push_local_rtsp: 把 H264 AU 发送到本地 RTSP 客户端，为对外观看链路提供可播流。
                // - push_rtp: 把同一帧编码流进一步送到 RTP/UDP 传输链路，供远端解码器消费。
                if (!video_pipeline_platform_push_local_rtsp(au_buf.data(), au_buf.size(), au_has_key))
                    rtsp_push_failed = 1;
                if (!au_buf.empty()) {
                    const td_u32 timestamp90k = static_cast<td_u32>((au_pts_us / 100) * 9 +
                        ((au_pts_us % 100) * 9) / 100);
                    video_pipeline_platform_push_rtp(au_buf.data(), au_buf.size(), au_has_idr,
                                                     timestamp90k);
                    // 同一 AU 再喂一路 HLS 转封装，供 lighttpd 托管给网页预览。
                    hls_writer_write_access_unit(au_buf.data(), au_buf.size(),
                                                 static_cast<int64_t>(timestamp90k),
                                                 au_has_idr,
                                                 g_yolov8_ctx.venc_payload == OT_PT_H265);
                    // 低延迟通道：同一 AU 打成 FLV 标签，由内置 HTTP 服务推送。
                    flv_stream_write_access_unit(au_buf.data(), au_buf.size(),
                                                 static_cast<int64_t>(timestamp90k),
                                                 au_has_idr,
                                                 g_yolov8_ctx.venc_payload == OT_PT_H265);
                    // 手动录像：网页点“录像”后才真正封装，未录像时直接返回。
                    record_writer_write_access_unit(au_buf.data(), au_buf.size(),
                                                    static_cast<int64_t>(timestamp90k),
                                                    au_has_idr,
                                                    g_yolov8_ctx.venc_payload == OT_PT_H265);
                }
            }
            au_buf.clear();
            au_has_key = TD_FALSE;
            au_has_idr = TD_FALSE;
            au_pts_us = 0;
        }
    }
    if (!au_buf.empty())
    {
        venc_trace_log("[yolov8][trace] drop incomplete AU without frame_end size=%zu\n", au_buf.size());
    }
    if (rtsp_push_failed)
    {
        venc_trace_log("[yolov8][trace] rtsp raw NAL push failed (no client or send failure)\n");
    }
    // 6) 取流结束后必须显式释放 stream 句柄，并通知 buffer 轮询状态回收。
    //    否则 VENC 仍持有资源，下一轮 query_status/get_stream 会持续看到旧数据，甚至出现队列卡住。
    (void)ss_mpi_venc_release_stream(g_yolov8_ctx.venc_chn, &stream);
    venc_release_one_pending_block();
    if (drained)
        *drained = TD_TRUE;
    return 0;
}

// 初始化 VENC / VB 系统，为后续编码输出和 RTP 推流预留底层资源。
// 这里会根据分辨率和是否存在硬件解码器计算合适的 buffer size，并决定是否复用已有 VB 配置，
// 从而避免重复初始化导致的资源冲突或访问超时。
/*
 * @brief 初始化 VENC 系统、公共 VB 配置和编码专用 VB pool。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
td_s32 yolov8_init_venc_system(td_u32 width, td_u32 height, int hw_decoder, ot_payload_type type)
{
    ot_pic_buf_attr pic_buf_attr;
    ot_vb_calc_cfg calc_cfg;
    ot_vb_cfg vb_cfg;
    ot_vb_pool_cfg venc_pool_cfg;
    ot_pic_buf_attr vdec_buf_attr;
    td_u32 vdec_pic_size = 0;
    td_u32 vdec_tmv_size = 0;
    td_bool reuse_vb = TD_FALSE;
    td_s32 ret;
    if (g_yolov8_ctx.venc_sys_inited)
        return TD_SUCCESS;
    if (width == 0 || height == 0)
    {
        fprintf(stderr, "[yolov8] invalid VENC SYS/VB dimensions %ux%u\n", width, height);
        return TD_FAILURE;
    }
    // 这里先绑定输出分辨率和 VB 的布局要求，确定 YUV 420 的线性缓存大小。
    // 之后 VENC 编码器创建时需要使用这个尺寸来分配 buffer，避免编码器拿到不匹配的 stride/size。
    g_yolov8_ctx.venc_vb_pool = OT_VB_INVALID_POOL_ID;
    memset_s(&pic_buf_attr, sizeof(pic_buf_attr), 0, sizeof(pic_buf_attr));
    pic_buf_attr.width = width;
    pic_buf_attr.height = height;
    pic_buf_attr.align = OT_DEFAULT_ALIGN;
    pic_buf_attr.bit_width = OT_DATA_BIT_WIDTH_8;
    pic_buf_attr.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    pic_buf_attr.compress_mode = OT_COMPRESS_MODE_NONE;
    pic_buf_attr.video_format = OT_VIDEO_FORMAT_LINEAR;
    memset_s(&calc_cfg, sizeof(calc_cfg), 0, sizeof(calc_cfg));
    ot_common_get_pic_buf_cfg(&pic_buf_attr, &calc_cfg);
    if (calc_cfg.vb_size == 0 || calc_cfg.main_stride == 0 || calc_cfg.main_y_size == 0)
    {
        fprintf(stderr, "[yolov8] invalid linear VB calculation size=%u stride=%u y_size=%u for %ux%u\n",
                calc_cfg.vb_size, calc_cfg.main_stride, calc_cfg.main_y_size, width, height);
        return TD_FAILURE;
    }
    memset_s(&vb_cfg, sizeof(vb_cfg), 0, sizeof(vb_cfg));
    vb_cfg.max_pool_cnt = 1;
    vb_cfg.common_pool[0].blk_cnt = hw_decoder ? 16 : 8;
    vb_cfg.common_pool[0].blk_size = calc_cfg.vb_size;
    vb_cfg.common_pool[0].remap_mode = OT_VB_REMAP_MODE_NOCACHE;
    if (hw_decoder)
    {
        // 如果存在硬件解码器，则额外计算 VDEC 需要的 pic/tmv buffer，
        // 这样编码和解码共享同一套 VB 资源时，不会出现分配不足的问题。
        memset_s(&vdec_buf_attr, sizeof(vdec_buf_attr), 0, sizeof(vdec_buf_attr));
        vdec_buf_attr.width = width;
        vdec_buf_attr.height = height;
        vdec_buf_attr.align = OT_DEFAULT_ALIGN;
        vdec_buf_attr.bit_width = OT_DATA_BIT_WIDTH_8;
        vdec_buf_attr.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
        vdec_buf_attr.compress_mode = OT_COMPRESS_MODE_NONE;
        vdec_buf_attr.video_format = OT_VIDEO_FORMAT_TILE_64x16;
        vdec_pic_size = ot_vdec_get_pic_buf_size(type, &vdec_buf_attr);
        vdec_tmv_size = ot_vdec_get_tmv_buf_size(type, width, height);
        if (vdec_pic_size == 0 || vdec_tmv_size == 0)
        {
            fprintf(stderr, "[mpp-dec] invalid VDEC VB calculation pic=%u tmv=%u for %ux%u type=%d\n",
                    vdec_pic_size, vdec_tmv_size, width, height, type);
            return TD_FAILURE;
        }
    }
    // ss_mpi_vb_set_cfg 是为 VB 模块设定默认池分配策略，若系统中已经存在可兼容池，
    // 则有时需要走 reuse_vb 分支，避免重复初始化造成 OT_ERR_VB_BUSY。
    ret = ss_mpi_vb_set_cfg(&vb_cfg);
    venc_trace_log("[yolov8][trace] system init before ACL: vb_set_cfg ret=%#x size=%u\n", ret, calc_cfg.vb_size);
    if (ret == OT_ERR_VB_BUSY || ret == OT_ERR_VB_NOT_PERM)
    {
        ot_vb_cfg active_cfg;
        td_bool suitable_pool = TD_FALSE;
        memset_s(&active_cfg, sizeof(active_cfg), 0, sizeof(active_cfg));
        ret = ss_mpi_vb_get_cfg(&active_cfg);
        if (ret != TD_SUCCESS)
        {
            fprintf(stderr, "[yolov8] vb_get_cfg after active-state error failed ret=%#x\n", ret);
            return ret;
        }
        for (td_u32 index = 0; index < active_cfg.max_pool_cnt && index < OT_VB_MAX_COMMON_POOLS; ++index)
        {
            if (active_cfg.common_pool[index].blk_cnt > 0 &&
                active_cfg.common_pool[index].blk_size >= calc_cfg.vb_size)
            {
                suitable_pool = TD_TRUE;
                fprintf(stderr, "[yolov8] reuse active VB pool index=%u block_size=%llu count=%u\n",
                        index, (unsigned long long)active_cfg.common_pool[index].blk_size,
                        active_cfg.common_pool[index].blk_cnt);
                break;
            }
        }
        if (suitable_pool == TD_FALSE)
        {
            fprintf(stderr, "[yolov8] active VB config has no pool for linear frame size=%u\n", calc_cfg.vb_size);
            return OT_ERR_VB_SIZE_NOT_ENOUGH;
        }
        reuse_vb = TD_TRUE;
    }
    else if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] vb_set_cfg failed ret=%#x linear_size=%u count=%u\n",
                ret, calc_cfg.vb_size, vb_cfg.common_pool[0].blk_cnt);
        return ret;
    }
    // 只有在未复用已有 VB 配置时，才执行 ss_mpi_vb_init()/ss_mpi_sys_init()。
    // 这一步决定底层 VB 子系统和系统模块是否可用；一旦成功，后面的 VENC 创建和数据发送都可以依赖统一的内存池。
    if (reuse_vb == TD_FALSE)
    {
        ret = ss_mpi_vb_init();
        venc_trace_log("[yolov8][trace] system init before ACL: vb_init ret=%#x\n", ret);
        if (ret != TD_SUCCESS)
        {
            fprintf(stderr, "[yolov8] vb_init failed ret=%#x linear_size=%u count=%u\n",
                    ret, calc_cfg.vb_size, vb_cfg.common_pool[0].blk_cnt);
            return ret;
        }
    }
    // ss_mpi_sys_init() 用于初始化 MPP 系统级组件，确保 VENC/VDEC/VPSs 等功能模块可以在同一系统上协同工作。
    ret = ss_mpi_sys_init();
    venc_trace_log("[yolov8][trace] system init before ACL: sys_init ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[yolov8] sys_init failed ret=%#x\n", ret);
        if (reuse_vb == TD_FALSE)
            (void)ss_mpi_vb_exit();
        return ret;
    }
    memset_s(&venc_pool_cfg, sizeof(venc_pool_cfg), 0, sizeof(venc_pool_cfg));
    // VENC 自己需要一个独立的 VB pool，用来保存待编码帧和输出包的临时 buffer。
    // blk_size 需要按 YUV 420 线性缓存和对齐要求做修正，否则后续 mmap/phys 地址对齐可能失败。
    venc_pool_cfg.blk_cnt = kYolov8VencPendingBlockMax;
    venc_pool_cfg.blk_size = OT_ALIGN_UP(calc_cfg.vb_size + kYolov8VencUvAddrAlign - 1,
                                         kYolov8VencUvAddrAlign);
    venc_pool_cfg.remap_mode = OT_VB_REMAP_MODE_CACHED;
    g_yolov8_ctx.venc_vb_pool = ss_mpi_vb_create_pool(&venc_pool_cfg);
    fprintf(stderr, "[yolov8] create aligned VENC VB pool=%u image_size=%u block_size=%llu count=%u\n",
            g_yolov8_ctx.venc_vb_pool, calc_cfg.vb_size,
            (unsigned long long)venc_pool_cfg.blk_size, venc_pool_cfg.blk_cnt);
    if (g_yolov8_ctx.venc_vb_pool == OT_VB_INVALID_POOL_ID)
    {
        fprintf(stderr, "[yolov8] create aligned VENC VB pool failed image_size=%u block_size=%llu count=%u\n",
                calc_cfg.vb_size, (unsigned long long)venc_pool_cfg.blk_size, venc_pool_cfg.blk_cnt);
        (void)ss_mpi_sys_exit();
        if (reuse_vb == TD_FALSE)
            (void)ss_mpi_vb_exit();
        return TD_FAILURE;
    }
    g_yolov8_ctx.venc_stride = calc_cfg.main_stride;
    g_yolov8_ctx.venc_buf_size = calc_cfg.vb_size;
    g_yolov8_ctx.venc_y_size = calc_cfg.main_y_size;
    g_yolov8_ctx.venc_vb_blk_size = (td_u32)venc_pool_cfg.blk_size;
    g_yolov8_ctx.venc_sys_inited = 1;
    g_yolov8_ctx.venc_vb_owned = reuse_vb == TD_FALSE ? 1 : 0;
    g_mpp_decode_ctx.linear_y_size = calc_cfg.main_y_size;
    g_mpp_decode_ctx.linear_buf_size = calc_cfg.vb_size;
    g_mpp_decode_ctx.vdec_pic_size = vdec_pic_size;
    g_mpp_decode_ctx.vdec_tmv_size = vdec_tmv_size;
    if (hw_decoder)
    {
        fprintf(stderr, "[mpp-dec] VB common linear=%u x%u, module pic=%u x4%s\n",
                calc_cfg.vb_size, vb_cfg.common_pool[0].blk_cnt, vdec_pic_size,
                type == OT_PT_H264 ? " (H264 IP mode)" : "");
    }
    return TD_SUCCESS;
}

// ================== VENC 推送 YUV420 帧 ====================
/**
 * @brief 初始化 MPP VENC 通道属性。输出格式由 open_encoder() 保存到 venc_payload，
 * @param frame 视频帧；像素格式、尺寸及可写性须满足当前处理阶段要求。
 * @return TD_SUCCESS 表示成功；否则为 TD_FAILURE 或底层 SDK 错误码。
 */
static td_s32 venc_push_yuv420_frame(const AVFrame *frame)
{
    ot_venc_chn_attr chn_attr;
    ot_venc_start_param start_param;
    ot_venc_frame_lost_strategy lost_strategy = {};
    ot_venc_chn_param channel_param = {};
    td_u32 rc_fps;
    td_u32 bit_rate;
    td_bool use_cbr;
    td_s32 ret;
    if (!frame)
    {
        venc_trace_log("[yolov8][trace] venc init: null frame\n");
        return TD_FAILURE;
    }
    if (g_yolov8_ctx.venc_ready)
        return TD_SUCCESS;
    if (!g_yolov8_ctx.venc_sys_inited)
    {
        venc_trace_log("[yolov8][trace] venc init rejected: SYS/VB not initialized before ACL\n");
        return TD_FAILURE;
    }
    // 初始化 MPP VENC 通道属性。输出格式由 open_encoder() 保存到 venc_payload，
    // 因而同一条解码、叠加和 RTSP 链路可以选择 H.264 或 H.265 输出。
    memset_s(&chn_attr, sizeof(chn_attr), 0, sizeof(chn_attr));
    const bool h264 = g_yolov8_ctx.venc_payload == OT_PT_H264;
    const ot_payload_type payload_type = h264 ? OT_PT_H264 : OT_PT_H265;
    chn_attr.venc_attr.type = payload_type;
    chn_attr.venc_attr.max_pic_width = (td_u32)frame->width;
    chn_attr.venc_attr.max_pic_height = (td_u32)frame->height;
    chn_attr.venc_attr.pic_width = (td_u32)frame->width;
    chn_attr.venc_attr.pic_height = (td_u32)frame->height;
    chn_attr.venc_attr.is_by_frame = TD_TRUE;
    chn_attr.venc_attr.profile = h264 ? 1 : 0;
    chn_attr.venc_attr.buf_size = OT_ALIGN_UP(((td_u32)frame->width * (td_u32)frame->height * 3U) / 4U, 64U);
    if (h264) {
        chn_attr.venc_attr.h264_attr.frame_buf_ratio = kYolov8VencFrameBufRatioMin;
        chn_attr.venc_attr.h264_attr.rcn_ref_share_buf_en = TD_FALSE;
    } else {
        chn_attr.venc_attr.h265_attr.frame_buf_ratio = kYolov8VencFrameBufRatioMin;
        chn_attr.venc_attr.h265_attr.rcn_ref_share_buf_en = TD_FALSE;
    }
    rc_fps = yolov8_get_rc_fps();
    const td_u64 scaled_bit_rate = (4096ULL * (td_u64)frame->width * (td_u64)frame->height) /
                                   (1920ULL * 1080ULL);
    const td_u32 max_bit_rate = (td_u32)std::min<td_u64>(
                                                        h264 ? kRtpH264MaxBitRateKbps : kRtpH265MaxBitRateKbps,
                                                        std::max<td_u64>(1024ULL, scaled_bit_rate));
    use_cbr = kRtpH264UseCbr;
    bit_rate = use_cbr ? kRtpH264CbrBitRateKbps : max_bit_rate;
    if (use_cbr)
    {
        if (h264) {
            chn_attr.rc_attr.rc_mode = OT_VENC_RC_MODE_H264_CBR;
            chn_attr.rc_attr.h264_cbr.gop = rc_fps;
            chn_attr.rc_attr.h264_cbr.stats_time = 1;
            chn_attr.rc_attr.h264_cbr.src_frame_rate = rc_fps;
            chn_attr.rc_attr.h264_cbr.dst_frame_rate = rc_fps;
            chn_attr.rc_attr.h264_cbr.bit_rate = bit_rate;
        } else {
            chn_attr.rc_attr.rc_mode = OT_VENC_RC_MODE_H265_CBR;
            chn_attr.rc_attr.h265_cbr.gop = rc_fps;
            chn_attr.rc_attr.h265_cbr.stats_time = 1;
            chn_attr.rc_attr.h265_cbr.src_frame_rate = rc_fps;
            chn_attr.rc_attr.h265_cbr.dst_frame_rate = rc_fps;
            chn_attr.rc_attr.h265_cbr.bit_rate = bit_rate;
        }
        fprintf(stderr, "[yolov8][venc] %s CBR: %dx%d, fps=%u, gop=%u, bitrate=%u kbps\n",
                h264 ? "H264" : "H265", frame->width, frame->height, rc_fps, rc_fps, bit_rate);
    }
    else
    {
        if (h264) {
            chn_attr.rc_attr.rc_mode = OT_VENC_RC_MODE_H264_AVBR;
            chn_attr.rc_attr.h264_avbr.gop = rc_fps;
            chn_attr.rc_attr.h264_avbr.stats_time = 1;
            chn_attr.rc_attr.h264_avbr.src_frame_rate = rc_fps;
            chn_attr.rc_attr.h264_avbr.dst_frame_rate = rc_fps;
            chn_attr.rc_attr.h264_avbr.max_bit_rate = bit_rate;
        } else {
            chn_attr.rc_attr.rc_mode = OT_VENC_RC_MODE_H265_AVBR;
            chn_attr.rc_attr.h265_avbr.gop = rc_fps;
            chn_attr.rc_attr.h265_avbr.stats_time = 1;
            chn_attr.rc_attr.h265_avbr.src_frame_rate = rc_fps;
            chn_attr.rc_attr.h265_avbr.dst_frame_rate = rc_fps;
            chn_attr.rc_attr.h265_avbr.max_bit_rate = bit_rate;
        }
        fprintf(stderr, "[yolov8][venc] %s AVBR: %dx%d, fps=%u, gop=%u, max=%u kbps\n",
                h264 ? "H264" : "H265", frame->width, frame->height, rc_fps, rc_fps, bit_rate);
    }
    chn_attr.gop_attr.gop_mode = OT_VENC_GOP_MODE_NORMAL_P;
    chn_attr.gop_attr.normal_p.ip_qp_delta = 0;
    // ss_mpi_venc_create_chn 创建实际的编码通道，之后调用 ss_mpi_venc_start_chn 才真正开始接收图像帧。
    ret = ss_mpi_venc_create_chn(g_yolov8_ctx.venc_chn, &chn_attr);
    venc_trace_log("[yolov8][trace] venc init: create_chn ret=%#x chn=%d\n", ret, g_yolov8_ctx.venc_chn);
    if (ret != TD_SUCCESS)
    {
        yolov8_free_encoder();
        return TD_FAILURE;
    }
    // 通道帧率转换与码控丢帧是独立开关，不能只设置 RC 的 src/dst=25。
    ret = ss_mpi_venc_get_chn_param(g_yolov8_ctx.venc_chn, &channel_param);
    if (ret == TD_SUCCESS)
    {
        fprintf(stderr, "[video] VENC channel original frame-rate=%d/%d depth=%u\n",
                channel_param.frame_rate.src_frame_rate, channel_param.frame_rate.dst_frame_rate,
                channel_param.in_depth);
        channel_param.frame_rate.src_frame_rate = -1;
        channel_param.frame_rate.dst_frame_rate = -1;
        ret = ss_mpi_venc_set_chn_param(g_yolov8_ctx.venc_chn, &channel_param);
    }
    if (ret == TD_SUCCESS)
        ret = ss_mpi_venc_get_frame_lost_strategy(g_yolov8_ctx.venc_chn, &lost_strategy);
    if (ret == TD_SUCCESS)
    {
        lost_strategy.enable = TD_FALSE;
        ret = ss_mpi_venc_set_frame_lost_strategy(g_yolov8_ctx.venc_chn, &lost_strategy);
    }
    fprintf(stderr, "[video] VENC target=25 channel-fps=passthrough frame-lost=off ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
    {
        (void)ss_mpi_venc_destroy_chn(g_yolov8_ctx.venc_chn);
        return ret;
    }
    start_param.recv_pic_num = -1;
    ret = ss_mpi_venc_start_chn(g_yolov8_ctx.venc_chn, &start_param);
    venc_trace_log("[yolov8][trace] venc init: start_chn ret=%#x\n", ret);
    if (ret != TD_SUCCESS)
    {
        yolov8_free_encoder();
        return TD_FAILURE;
    }
    // 编码通道创建成功后，更新状态位，表示后续送帧阶段可进入正常编码循环。
    video_pipeline_platform_set_venc_codec(h264);
    g_yolov8_ctx.venc_ready = 1;
    video_pipeline_platform_set_venc_ready(true);
    g_yolov8_ctx.enc_ready = 1;
    g_yolov8_ctx.encode_pts = 0;
    g_yolov8_ctx.venc_idr_requested = 0;
    g_yolov8_ctx.venc_trace_frames = 0;
    g_h264_stats = H264RuntimeStats();
    venc_trace_log("[yolov8][trace] venc init: success stride=%u vb_size=%u y_size=%u\n",
                   g_yolov8_ctx.venc_stride, g_yolov8_ctx.venc_buf_size, g_yolov8_ctx.venc_y_size);
    return TD_SUCCESS;
}

// ================== 打开编码器 ====================
/*
 * @brief 打开编码器相关的 H264 dump 和 VENC trace 文件。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_open_encoder(enum AVCodecID codec_id, AVRational fps)
{
    // 保存源编码格式及帧率，初始化编码状态并按环境设置打开 dump/trace 文件；
    // 实际硬件通道由后续编码初始化路径使用。
    const char *dump_path, *trace_path;
    if (codec_id != AV_CODEC_ID_H264 && codec_id != AV_CODEC_ID_HEVC)
        return -1;
    g_yolov8_ctx.venc_payload = codec_id == AV_CODEC_ID_H264 ? OT_PT_H264 : OT_PT_H265;
    g_yolov8_ctx.fps = fps;
    dump_path = getenv("ONVIF_YOLOV8_DUMP_H264");
    if (dump_path && dump_path[0] != '\0' && !g_yolov8_ctx.dump_fp)
    {
        g_yolov8_ctx.dump_fp = fopen(dump_path, "wb");
        if (!g_yolov8_ctx.dump_fp)
        {
            fprintf(stderr, "[yolov8] failed to open dump file: %s\n", dump_path);
        }
        else
        {
            fprintf(stderr, "[yolov8] dumping encoded stream to %s\n", dump_path);
        }
    }
    trace_path = getenv("ONVIF_YOLOV8_TRACE_TXT");
    if (trace_path && trace_path[0] != '\0' && !g_yolov8_ctx.trace_fp)
    {
        g_yolov8_ctx.trace_fp = fopen(trace_path, "w");
        if (!g_yolov8_ctx.trace_fp)
        {
            fprintf(stderr, "[yolov8] failed to open trace file: %s\n", trace_path);
        }
        else
        {
            fprintf(stderr, "[yolov8] dumping venc trace to %s\n", trace_path);
            venc_trace_log("[yolov8][trace] opened trace file: %s\n", trace_path);
        }
    }
    return 0;
}

// ================== 编码并推送 YUV 帧 ====================
/*
 * @brief 将 AVFrame 的 YUV 数据复制到 VENC VB，并编码后推送到 RTSP/RTP 链路。
 * @return 0 表示成功；VENC_LOCAL_ERR_* 表示本地参数或资源错误，其他非零值来自 SDK。
 */
int yolov8_encode_and_push_frame(AVFrame *frame)
{
    const uint64_t input_start_us = media_time_us();
    ot_video_frame_info video_frame;
    ot_vb_blk vb_blk;
    td_phys_addr_t vb_base_phys, vb_phys;
    td_u8 *vb_virt = NULL;
    td_u8 *dst;
    td_s32 ret;
    td_bool drained = TD_FALSE;
    ot_pixel_format pixel_format;
    td_u32 chroma_plane_offset;
    venc_trace_log("[yolov8][trace] encode enter frame=%dx%d fmt=%d venc_ready=%d\n",
                   frame ? frame->width : -1, frame ? frame->height : -1, frame ? frame->format : -1, g_yolov8_ctx.venc_ready);
    if (!frame)
    {
        venc_trace_log("[yolov8][trace] encode early return: null frame\n");
        return VENC_LOCAL_ERR_NULL_FRAME;
    }
    if (!g_yolov8_ctx.venc_ready)
    {
        // 首次编码之前必须先初始化 VENC 通道；否则底层编码器还没有创建，后续 send_frame() 会失败。
        if (venc_push_yuv420_frame(frame) != TD_SUCCESS)
        {
            venc_trace_log("[yolov8][trace] venc_push_yuv420_frame failed\n");
            return VENC_LOCAL_ERR_INIT;
        }
        venc_trace_log("[yolov8][trace] venc initialized successfully\n");
    }
    if (!is_planar_420_format(frame->format) && frame->format != AV_PIX_FMT_NV12 && frame->format != AV_PIX_FMT_NV21)
    {
        venc_trace_log("[yolov8][trace] unsupported frame format=%d\n", frame->format);
        return VENC_LOCAL_ERR_FORMAT;
    }
    ret = venc_drain_stream_once(&drained);
    if (ret != 0)
        return ret;
    // 允许两帧在途，覆盖异步编码延迟；同池 VPSS 还需要剩余 VB，不能填满整个池。
    if (g_yolov8_ctx.pending_vb_count >= 2)
    {
        static uint64_t backpressure_drops = 0;
        if (++backpressure_drops <= 3 || backpressure_drops % 100 == 0)
            fprintf(stderr, "[video] VENC input full: pending=%u dropped=%llu\n",
                    g_yolov8_ctx.pending_vb_count, (unsigned long long)backpressure_drops);
        venc_trace_log("[yolov8][trace] backpressure gate: pending=%u drop one input frame\n", g_yolov8_ctx.pending_vb_count);
        return 0;
    }
    // 这里把 FFmpeg 的 NV12/NV21/YUV420P 转为 MPP 需要的 YVU semiplanar 格式。
    // 具体是把 Y 平面和 UV 平面分开写入到物理地址上，之后设置 video_frame.video_frame.phys_addr[0/1]。
    pixel_format = (frame->format == AV_PIX_FMT_NV12) ? OT_PIXEL_FORMAT_YUV_SEMIPLANAR_420 : OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    chroma_plane_offset = g_yolov8_ctx.venc_y_size;
    memset_s(&video_frame, sizeof(video_frame), 0, sizeof(video_frame));
    video_frame.video_frame.width = (td_u32)frame->width;
    video_frame.video_frame.height = (td_u32)frame->height;
    video_frame.video_frame.pixel_format = pixel_format;
    video_frame.video_frame.video_format = OT_VIDEO_FORMAT_LINEAR;
    video_frame.video_frame.compress_mode = OT_COMPRESS_MODE_NONE;
    video_frame.video_frame.dynamic_range = OT_DYNAMIC_RANGE_SDR8;
    video_frame.video_frame.field = OT_VIDEO_FIELD_FRAME;
    const td_u64 pts_frame_index = (td_u64)g_yolov8_ctx.encode_pts;
    const td_u32 fps = yolov8_get_rc_fps();
    video_frame.video_frame.time_ref = (td_u32)pts_frame_index;
    video_frame.video_frame.pts = (pts_frame_index * 1000000ULL) / (fps > 0 ? fps : 25);
    g_yolov8_ctx.encode_pts++;
    video_frame.mod_id = OT_ID_VENC;
    // 1) 从 VENC 专用 VB pool 中申请一个对齐 buffer，确保 Y 和 UV 平面都位于正确偏移位置。
    vb_blk = venc_get_aligned_vb_blk(g_yolov8_ctx.venc_buf_size, &vb_base_phys, &vb_phys);
    if (vb_blk == OT_VB_INVALID_HANDLE)
    {
        venc_trace_log("[yolov8][trace] failed to get aligned vb blk size=%u align=%#x\n",
                       g_yolov8_ctx.venc_buf_size, kYolov8VencUvAddrAlign);
        return VENC_LOCAL_ERR_NO_VB;
    }
    // 2) 将物理地址映射成虚拟地址，后续 memcpy 的目标就落在这块属于 VENC 的 VB 空间中。
    vb_virt = (td_u8 *)ss_mpi_sys_mmap_cached(vb_base_phys, g_yolov8_ctx.venc_vb_blk_size);
    if (!vb_virt)
    {
        venc_trace_log("[yolov8][trace] ss_mpi_sys_mmap failed phys=%#llx size=%u\n",
                       (unsigned long long)vb_base_phys, g_yolov8_ctx.venc_vb_blk_size);
        (void)ss_mpi_vb_release_blk(vb_blk);
        return VENC_LOCAL_ERR_MMAP;
    }
    dst = vb_virt + (size_t)(vb_phys - vb_base_phys);
    if (is_planar_420_format(frame->format))
    {
        // td_u32 y_size = (td_u32)frame->width * (td_u32)frame->height;
        td_u32 y;
        for (y = 0; y < (td_u32)frame->height; ++y)
        {
            memcpy(dst + y * g_yolov8_ctx.venc_stride, frame->data[0] + y * frame->linesize[0], (td_u32)frame->width);
        }
        td_u8 *uv = dst + g_yolov8_ctx.venc_y_size;
        for (y = 0; y < (td_u32)frame->height / 2; ++y)
        {
            td_u8 *line = uv + y * g_yolov8_ctx.venc_stride;
            const td_u8 *u = frame->data[1] + y * frame->linesize[1];
            const td_u8 *v = frame->data[2] + y * frame->linesize[2];
            td_u32 x;
            for (x = 0; x < (td_u32)frame->width / 2; ++x)
            {
                line[2 * x] = v[x];
                line[2 * x + 1] = u[x];
            }
        }
    }
    else
    {
        td_u8 *uv = dst + g_yolov8_ctx.venc_y_size;
        if ((td_u32)frame->linesize[0] == g_yolov8_ctx.venc_stride &&
            (td_u32)frame->linesize[1] == g_yolov8_ctx.venc_stride)
        {
            memcpy(dst, frame->data[0], g_yolov8_ctx.venc_y_size);
            memcpy(uv, frame->data[1], g_yolov8_ctx.venc_y_size / 2);
        }
        else
        {
            for (td_u32 y = 0; y < (td_u32)frame->height; ++y)
            {
                memcpy(dst + y * g_yolov8_ctx.venc_stride,
                       frame->data[0] + y * frame->linesize[0], (td_u32)frame->width);
            }
            for (td_u32 y = 0; y < (td_u32)frame->height / 2; ++y)
            {
                memcpy(uv + y * g_yolov8_ctx.venc_stride,
                       frame->data[1] + y * frame->linesize[1], (td_u32)frame->width);
            }
        }
    }
    // 把 CPU 写入的图像提交到物理内存，VENC 才能看见 OSD 和最新像素。
    ret = ss_mpi_sys_flush_cache(vb_base_phys, vb_virt, g_yolov8_ctx.venc_vb_blk_size);
    if (ret != TD_SUCCESS)
    {
        fprintf(stderr, "[video] VENC cache sync failed ret=%#x\n", ret);
        (void)ss_mpi_sys_munmap(vb_virt, g_yolov8_ctx.venc_vb_blk_size);
        (void)ss_mpi_vb_release_blk(vb_blk);
        return ret;
    }
    video_frame.pool_id = ss_mpi_vb_handle_to_pool_id(vb_blk);
    video_frame.video_frame.header_phys_addr[0] = 0;
    video_frame.video_frame.header_phys_addr[1] = 0;
    video_frame.video_frame.header_virt_addr[0] = NULL;
    video_frame.video_frame.header_virt_addr[1] = NULL;
    video_frame.video_frame.phys_addr[0] = vb_phys;
    video_frame.video_frame.phys_addr[1] = vb_phys + chroma_plane_offset;
    video_frame.video_frame.virt_addr[0] = dst;
    video_frame.video_frame.virt_addr[1] = dst + chroma_plane_offset;
    video_frame.video_frame.header_stride[0] = 0;
    video_frame.video_frame.header_stride[1] = 0;
    video_frame.video_frame.stride[0] = g_yolov8_ctx.venc_stride;
    video_frame.video_frame.stride[1] = g_yolov8_ctx.venc_stride;
    // 3) 发送前，要求编码器生成一个新 IDR 关键帧，保证后续解码端能从关键帧重新同步。
    if (!g_yolov8_ctx.venc_idr_requested)
    {
        td_s32 idr_ret = ss_mpi_venc_request_idr(g_yolov8_ctx.venc_chn, TD_TRUE);
        if (idr_ret != TD_SUCCESS)
        {
            fprintf(stderr, "[yolov8] request idr failed: %#x\n", idr_ret);
            venc_trace_log("[yolov8][trace] request_idr failed ret=%#x\n", idr_ret);
        }
        else
        {
            g_yolov8_ctx.venc_idr_requested = 1;
            venc_trace_log("[yolov8][trace] request_idr ok\n");
        }
    }
    // 4) 真正调用 MPP 的 ss_mpi_venc_send_frame 把 YUV 数据送到编码器。
    //    若编码器参数不合法，说明本次图像尺寸、stride 或 VB 配置有不匹配，必须先 drain 再丢弃当前帧。
    const uint64_t send_start_us = media_time_us();
    ret = ss_mpi_venc_send_frame(g_yolov8_ctx.venc_chn, &video_frame, 100);
    const uint64_t send_end_us = media_time_us();
    venc_trace_log("[yolov8][trace] send_frame ret=%#x pool=%u phys0=%#llx phys1=%#llx stride=%u\n",
                   ret, video_frame.pool_id,
                   (unsigned long long)video_frame.video_frame.phys_addr[0],
                   (unsigned long long)video_frame.video_frame.phys_addr[1],
                   video_frame.video_frame.stride[0]);
    if (ret == OT_ERR_VENC_ILLEGAL_PARAM)
    {
        td_bool drained_retry = TD_FALSE;
        venc_trace_log("[yolov8][trace] send_frame illegal param, drain and drop this frame\n");
        (void)venc_drain_stream_once(&drained_retry);
        (void)ss_mpi_sys_munmap(vb_virt, g_yolov8_ctx.venc_vb_blk_size);
        (void)ss_mpi_vb_release_blk(vb_blk);
        return 0;
    }
    if (ret != TD_SUCCESS)
    {
        (void)ss_mpi_sys_munmap(vb_virt, g_yolov8_ctx.venc_vb_blk_size);
        (void)ss_mpi_vb_release_blk(vb_blk);
        return ret;
    }
    // 5) 送帧成功后，加入 pending 队列，等待后续 drain_stream 轮询把编码后的 H264 包取回并送到输出链路。
    venc_queue_pending_block(vb_blk, vb_virt);
    vb_blk = OT_VB_INVALID_HANDLE;
    vb_virt = NULL;
    ret = venc_drain_stream_once(&drained);
    if (ret != 0)
        return ret;
    static uint64_t window_us = 0, submitted = 0, prepare_us = 0, send_us = 0, drain_us = 0;
    if (window_us == 0)
        window_us = input_start_us;
    ++submitted;
    prepare_us += send_start_us - input_start_us;
    send_us += send_end_us - send_start_us;
    const uint64_t end_us = media_time_us();
    drain_us += end_us - send_end_us;
    if (end_us - window_us >= 5000000)
    {
        fprintf(stderr, "[video] VENC input fps=%.1f submitted=%llu ms{prepare=%.2f send=%.2f drain=%.2f} cached=yes\n",
                submitted * 1000000.0 / (end_us - window_us), (unsigned long long)submitted,
                prepare_us / (submitted * 1000.0), send_us / (submitted * 1000.0),
                drain_us / (submitted * 1000.0));
        window_us = end_us;
        submitted = prepare_us = send_us = drain_us = 0;
    }
    if (!drained)
    {
        venc_trace_log("[yolov8][trace] no packs yet, keep pipeline running\n");
    }
    return ret;
}

// ================== 编码并推送 YUV 帧到 MPP ====================
/*
 * @brief 直接把 MPP 输出帧送入 VENC；非法参数时回退到 AVFrame 转换路径。
 * @return 0 表示成功；非 0 表示参数、资源或底层操作失败。
 */
int yolov8_encode_and_push_mpp_frame(ot_video_frame_info *mpp_frame, AVFrame *frame)
{
    // 直接提交可复用的 MPP 帧到 VENC 并抽取编码输出；
    // 格式或硬件提交路径不适用时回退到 AVFrame 拷贝编码路径。
    td_bool drained = TD_FALSE;
    td_s32 ret;
    if (!mpp_frame || !frame)
        return VENC_LOCAL_ERR_NULL_FRAME;
    if (!g_yolov8_ctx.venc_ready && venc_push_yuv420_frame(frame) != TD_SUCCESS)
    {
        return VENC_LOCAL_ERR_INIT;
    }
    ret = venc_drain_stream_once(&drained);
    if (ret != TD_SUCCESS)
        return ret;
    const td_u64 pts_frame_index = (td_u64)g_yolov8_ctx.encode_pts++;
    const td_u32 fps = yolov8_get_rc_fps();
    mpp_frame->video_frame.time_ref = (td_u32)pts_frame_index;
    mpp_frame->video_frame.pts = (pts_frame_index * 1000000ULL) / (fps > 0 ? fps : 25);
    ret = ss_mpi_venc_send_frame(g_yolov8_ctx.venc_chn, mpp_frame, 100);
    if (ret == OT_ERR_VENC_ILLEGAL_PARAM)
    {
        return yolov8_encode_and_push_frame(frame);
    }
    if (ret != TD_SUCCESS)
        return ret;
    ret = venc_drain_stream_once(&drained);
    return ret;
}
