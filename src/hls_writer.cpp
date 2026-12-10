/**
 * @file hls_writer.cpp
 * @brief 基于 FFmpeg hls muxer 的轻量输出：不转码，只把 VENC 产出的 Annex-B AU 转封装为 TS 分片。
 *
 * 设计要点：
 * - 等第一个关键帧再创建 muxer，保证首片包含 SPS/PPS/VPS；
 * - 分片目录默认放在 /tmp，避免持续写 Flash；
 * - 停止时删除 m3u8 与残留分片，避免旧内容被浏览器继续拉到。
 */

#include "hls_writer.h"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <utility>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace
{
constexpr int HLS_SEGMENT_SECONDS = 1;   ///< 单片时长（与编码 GOP=1s 对齐）
constexpr int HLS_LIST_SIZE = 3;         ///< 只保留 3 片，减少播放器可回退的缓冲深度
constexpr const char *HLS_SEGMENT_NAME = "seg_%06d.ts";

std::mutex g_hls_mutex;
AVFormatContext *g_hls_ctx = nullptr;
AVStream *g_hls_stream = nullptr;
bool g_hls_active = false;
int64_t g_hls_base_pts = -1;
std::vector<uint8_t> g_hls_extradata;
char g_hls_dir[256] = {0};
bool g_hls_write_warned = false;

constexpr int HLS_VIEWER_IDLE_MS = 30000;  ///< 无观看心跳超过该时长即暂停封装
std::chrono::steady_clock::time_point g_hls_last_viewer;  ///< 最近一次观看心跳时间
bool g_hls_pause_logged = false;                          ///< 暂停日志只打一次

/** @brief 是否有活跃观看者（心跳在空闲阈值内）。 */
bool viewer_alive_locked(void)
{
    if (g_hls_last_viewer.time_since_epoch().count() == 0)
        return false;
    const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_hls_last_viewer).count();
    return idle < HLS_VIEWER_IDLE_MS;
}

/**
 * @brief 查找下一个 Annex-B 起始码。
 * @param pos 返回起始码位置（4 字节起始码时指向第一个 0）。
 * @param sc_len 返回起始码长度（3 或 4）。
 */
bool find_start_code(const uint8_t *data, size_t len, size_t from,
                     size_t *pos, size_t *sc_len)
{
    for (size_t i = from; i + 3 <= len; ++i)
    {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
        {
            if (i > 0 && data[i - 1] == 0)
            {
                *pos = i - 1;
                *sc_len = 4;
            }
            else
            {
                *pos = i;
                *sc_len = 3;
            }
            return true;
        }
    }
    return false;
}

/**
 * @brief 从关键帧 AU 中提取参数集，作为 muxer 的 extradata。
 *        H.264 取 SPS(7)/PPS(8)；H.265 取 VPS(32)/SPS(33)/PPS(34)。
 */
void collect_parameter_sets(const uint8_t *data, size_t len, bool hevc)
{
    std::vector<std::pair<size_t, size_t>> nals; // (起始码位置, NAL 起始位置)
    size_t from = 0;
    size_t pos = 0;
    size_t sc_len = 0;
    while (find_start_code(data, len, from, &pos, &sc_len))
    {
        nals.emplace_back(pos, pos + sc_len);
        from = pos + sc_len;
    }

    g_hls_extradata.clear();
    for (size_t i = 0; i < nals.size(); ++i)
    {
        const size_t nal_start = nals[i].second;
        const size_t nal_end = (i + 1 < nals.size()) ? nals[i + 1].first : len;
        if (nal_start >= nal_end)
            continue;
        const int type = hevc ? ((data[nal_start] >> 1) & 0x3F) : (data[nal_start] & 0x1F);
        const bool keep = hevc ? (type == 32 || type == 33 || type == 34)
                               : (type == 7 || type == 8);
        if (!keep)
            continue;
        const uint8_t sc[4] = {0, 0, 0, 1};
        g_hls_extradata.insert(g_hls_extradata.end(), sc, sc + 4);
        g_hls_extradata.insert(g_hls_extradata.end(), data + nal_start, data + nal_end);
    }
}

/** @brief 创建目录（已存在视为成功）。 */
bool ensure_dir(const char *dir)
{
    if (mkdir(dir, 0755) == 0 || errno == EEXIST)
        return true;
    fprintf(stderr, "[hls] cannot create dir %s: %s\n", dir, strerror(errno));
    return false;
}

/** @brief 清理上次运行留下的 m3u8 和分片。 */
void clean_old_segments(const char *dir)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/index.m3u8", dir);
    unlink(path);

    DIR *dp = opendir(dir);
    if (!dp)
        return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dp)) != nullptr)
    {
        const size_t nl = strlen(ent->d_name);
        if (nl > 3 && strncmp(ent->d_name, "seg_", 4) == 0 &&
            strcmp(ent->d_name + nl - 3, ".ts") == 0)
        {
            snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
            unlink(path);
        }
    }
    closedir(dp);
}

/** @brief 用当前 AU 中的参数集创建 HLS muxer。 */
bool open_muxer(const uint8_t *data, size_t len, int64_t pts90k, bool hevc)
{
    collect_parameter_sets(data, len, hevc);
    if (g_hls_extradata.empty())
    {
        fprintf(stderr, "[hls] no SPS/PPS found in first key frame, retry later\n");
        return false;
    }

    char playlist[512];
    char segment_pattern[512];
    snprintf(playlist, sizeof(playlist), "%s/index.m3u8", g_hls_dir);
    snprintf(segment_pattern, sizeof(segment_pattern), "%s/%s", g_hls_dir, HLS_SEGMENT_NAME);

    if (avformat_alloc_output_context2(&g_hls_ctx, nullptr, "hls", playlist) < 0 || !g_hls_ctx)
    {
        fprintf(stderr, "[hls] alloc output context failed\n");
        g_hls_ctx = nullptr;
        return false;
    }

    const char *flags = "delete_segments+omit_endlist+independent_segments";
    av_opt_set(g_hls_ctx->priv_data, "hls_time", "1", 0);
    av_opt_set(g_hls_ctx->priv_data, "hls_init_time", "1", 0);
    av_opt_set_int(g_hls_ctx->priv_data, "hls_list_size", HLS_LIST_SIZE, 0);
    av_opt_set_int(g_hls_ctx->priv_data, "hls_delete_threshold", 1, 0);
    av_opt_set(g_hls_ctx->priv_data, "hls_flags", flags, 0);
    av_opt_set(g_hls_ctx->priv_data, "hls_segment_filename", segment_pattern, 0);

    g_hls_stream = avformat_new_stream(g_hls_ctx, nullptr);
    if (!g_hls_stream)
    {
        fprintf(stderr, "[hls] create stream failed\n");
        avformat_free_context(g_hls_ctx);
        g_hls_ctx = nullptr;
        return false;
    }

    AVCodecParameters *par = g_hls_stream->codecpar;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    par->extradata = static_cast<uint8_t *>(
        av_mallocz(g_hls_extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!par->extradata)
    {
        fprintf(stderr, "[hls] alloc extradata failed\n");
        avformat_free_context(g_hls_ctx);
        g_hls_ctx = nullptr;
        g_hls_stream = nullptr;
        return false;
    }
    memcpy(par->extradata, g_hls_extradata.data(), g_hls_extradata.size());
    par->extradata_size = static_cast<int>(g_hls_extradata.size());
    g_hls_stream->time_base = AVRational{1, 90000};

    if (avio_open(&g_hls_ctx->pb, playlist, AVIO_FLAG_WRITE) < 0)
    {
        fprintf(stderr, "[hls] cannot open %s\n", playlist);
        avformat_free_context(g_hls_ctx);
        g_hls_ctx = nullptr;
        g_hls_stream = nullptr;
        return false;
    }

    if (avformat_write_header(g_hls_ctx, nullptr) < 0)
    {
        fprintf(stderr, "[hls] write header failed\n");
        avio_closep(&g_hls_ctx->pb);
        avformat_free_context(g_hls_ctx);
        g_hls_ctx = nullptr;
        g_hls_stream = nullptr;
        return false;
    }

    g_hls_base_pts = pts90k;
    g_hls_write_warned = false;
    fprintf(stderr, "[hls] muxer started: %s (codec=%s)\n",
            playlist, hevc ? "H.265" : "H.264");
    return true;
}

void close_muxer_locked()
{
    if (g_hls_ctx)
    {
        av_write_trailer(g_hls_ctx);
        if (g_hls_ctx->pb)
            avio_closep(&g_hls_ctx->pb);
        avformat_free_context(g_hls_ctx);
    }
    g_hls_ctx = nullptr;
    g_hls_stream = nullptr;
    g_hls_base_pts = -1;
    g_hls_write_warned = false;
}
} // namespace

int hls_writer_start(const char *dir)
{
    std::lock_guard<std::mutex> lock(g_hls_mutex);
    close_muxer_locked();

    if (!dir || !dir[0])
        dir = "/tmp/hls";
    snprintf(g_hls_dir, sizeof(g_hls_dir), "%s", dir);
    if (!ensure_dir(g_hls_dir))
        return -1;

    clean_old_segments(g_hls_dir);
    g_hls_active = true;
    g_hls_last_viewer = std::chrono::steady_clock::time_point{};  // 等待网页心跳后再封装
    g_hls_pause_logged = false;
    fprintf(stderr, "[hls] output enabled: %s\n", g_hls_dir);
    return 0;
}

void hls_writer_stop(void)
{
    std::lock_guard<std::mutex> lock(g_hls_mutex);
    if (g_hls_active || g_hls_ctx)
    {
        close_muxer_locked();
        clean_old_segments(g_hls_dir);
        fprintf(stderr, "[hls] output stopped\n");
    }
    g_hls_active = false;
    g_hls_last_viewer = std::chrono::steady_clock::time_point{};
    g_hls_pause_logged = false;
}

int hls_writer_is_active(void)
{
    std::lock_guard<std::mutex> lock(g_hls_mutex);
    return g_hls_active ? 1 : 0;
}

void hls_writer_touch_viewer(void)
{
    std::lock_guard<std::mutex> lock(g_hls_mutex);
    if (!g_hls_active)
        return;
    g_hls_last_viewer = std::chrono::steady_clock::now();
    if (g_hls_pause_logged)
    {
        fprintf(stderr, "[hls] viewer active, resuming\n");
        g_hls_pause_logged = false;
    }
}

void hls_writer_write_access_unit(const uint8_t *data, size_t len,
                                  int64_t pts90k, int is_idr, int is_hevc)
{
    if (!data || len == 0)
        return;

    std::lock_guard<std::mutex> lock(g_hls_mutex);
    if (!g_hls_active)
        return;

    // 无观看者时停止封装：直接返回，省掉 TS 复用与写 tmpfs 的开销。
    if (!viewer_alive_locked())
    {
        if (g_hls_ctx)
        {
            close_muxer_locked();
            if (!g_hls_pause_logged)
            {
                fprintf(stderr, "[hls] no viewer, muxer paused\n");
                g_hls_pause_logged = true;
            }
        }
        return;
    }

    // 记录上一包的相对 pts，用于推算 duration；新建 muxer 时重置。
    static int64_t last_rel_pts = -1;

    if (!g_hls_ctx)
    {
        // 必须等关键帧，保证首个分片包含参数集且可独立解码。
        if (!is_idr)
            return;
        if (!open_muxer(data, len, pts90k, is_hevc != 0))
            return;
        last_rel_pts = -1;
    }

    AVPacket *pkt = av_packet_alloc();
    if (!pkt)
        return;
    if (av_new_packet(pkt, static_cast<int>(len)) < 0)
    {
        av_packet_free(&pkt);
        return;
    }
    memcpy(pkt->data, data, len);

    int64_t rel = pts90k - g_hls_base_pts;
    if (rel < 0)
        rel = 0;
    pkt->pts = rel;
    pkt->dts = rel;
    // duration 必须显式给出：为 0 时 FFmpeg 会逐包告警，
    // 且只能靠相邻 pts 猜分片时长，导致 EXTINF 不精确、抬高 HLS 延迟。
    pkt->duration = (last_rel_pts >= 0 && rel > last_rel_pts) ? (rel - last_rel_pts) : 3600;
    last_rel_pts = rel;
    pkt->stream_index = g_hls_stream->index;
    if (is_idr)
        pkt->flags |= AV_PKT_FLAG_KEY;

    const int ret = av_interleaved_write_frame(g_hls_ctx, pkt); // 内部会 unref
    av_packet_free(&pkt);
    if (ret < 0 && !g_hls_write_warned)
    {
        fprintf(stderr, "[hls] write frame failed: %d\n", ret);
        g_hls_write_warned = true;
    }
}
