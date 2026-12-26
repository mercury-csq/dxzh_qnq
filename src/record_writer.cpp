/**
 * @file record_writer.cpp
 * @brief 手动录像的 MPEG-TS 封装实现。
 * @details 网页“录像”按键经 Unix domain socket 到主程序后调用 begin/end；
 *          编码线程在每个 AU 上调用 write_access_unit，未在录像时立即返回，几乎零开销。
 */

#include "record_writer.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
}

namespace
{
/** @brief 单次录像上限，避免忘记停止把 Flash 写满。 */
constexpr int RECORD_MAX_SECONDS = 300;
/** @brief 目录下最多保留的录像文件数，超出后删最旧。 */
constexpr size_t RECORD_MAX_FILES = 10;
/** @brief 默认录像目录，与照片目录 /data/onvif_photos 同级。 */
constexpr const char *RECORD_DEFAULT_DIR = "/data/records";

std::mutex g_record_mutex;
AVFormatContext *g_record_ctx = nullptr;
AVStream *g_record_stream = nullptr;
std::string g_record_dir;
std::string g_record_path;
bool g_record_ready = false;       ///< 目录是否可用
bool g_recording = false;          ///< 用户已请求录像（含等待关键帧阶段）
int64_t g_base_pts = -1;
int64_t g_last_rel_pts = -1;
std::chrono::steady_clock::time_point g_begin_time;
bool g_write_warned = false;

/** @brief 查找下一个 Annex-B 起始码，用于从关键帧 AU 中提取参数集。 */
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
 * @brief 提取关键帧 AU 中的 VPS/SPS/PPS 作为 extradata。
 * @param data AU 起始地址。
 * @param len AU 长度。
 * @param hevc 是否 H.265。
 * @return Annex-B 形式拼接的参数集，失败时为空。
 */
std::vector<uint8_t> collect_parameter_sets(const uint8_t *data, size_t len, bool hevc)
{
    std::vector<std::pair<size_t, size_t>> nals;
    size_t from = 0;
    size_t pos = 0;
    size_t sc_len = 0;
    while (find_start_code(data, len, from, &pos, &sc_len))
    {
        nals.emplace_back(pos, pos + sc_len);
        from = pos + sc_len;
    }

    std::vector<uint8_t> extradata;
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
        extradata.insert(extradata.end(), sc, sc + 4);
        extradata.insert(extradata.end(), data + nal_start, data + nal_end);
    }
    return extradata;
}

/** @brief 递归创建目录，已存在视为成功。 */
bool ensure_dir(const std::string &path)
{
    if (path.empty())
        return false;
    if (mkdir(path.c_str(), 0755) == 0 || errno == EEXIST)
        return true;
    if (errno != ENOENT)
        return false;
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash == 0)
        return false;
    if (!ensure_dir(path.substr(0, slash)))
        return false;
    return mkdir(path.c_str(), 0755) == 0 || errno == EEXIST;
}

/** @brief 关闭 muxer 并写完 trailer；调用前必须已持锁。 */
void close_muxer_locked()
{
    if (g_record_ctx)
    {
        av_write_trailer(g_record_ctx);
        if (g_record_ctx->pb)
            avio_closep(&g_record_ctx->pb);
        avformat_free_context(g_record_ctx);
    }
    g_record_ctx = nullptr;
    g_record_stream = nullptr;
    g_base_pts = -1;
    g_last_rel_pts = -1;
    g_write_warned = false;
}

/** @brief 只保留最新若干个录像文件；调用前必须已持锁。 */
void enforce_file_limit_locked()
{
    DIR *dp = opendir(g_record_dir.c_str());
    if (!dp)
        return;

    std::vector<std::pair<time_t, std::string>> files;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dp)) != nullptr)
    {
        const std::string name = ent->d_name;
        if (name.size() < 12 || name.compare(0, 7, "record_") != 0 ||
            name.compare(name.size() - 3, 3, ".ts") != 0)
            continue;
        const std::string full = g_record_dir + "/" + name;
        struct stat st;
        if (stat(full.c_str(), &st) != 0)
            continue;
        files.emplace_back(st.st_mtime, full);
    }
    closedir(dp);

    if (files.size() <= RECORD_MAX_FILES)
        return;
    std::sort(files.begin(), files.end());
    const size_t remove_count = files.size() - RECORD_MAX_FILES;
    for (size_t i = 0; i < remove_count; ++i)
    {
        unlink(files[i].second.c_str());
        fprintf(stderr, "[record] removed old file: %s\n", files[i].second.c_str());
    }
}

/** @brief 结束本次录像并记录日志；调用前必须已持锁。 */
void finish_recording_locked(const char *reason)
{
    close_muxer_locked();
    g_recording = false;
    if (!g_record_path.empty())
        fprintf(stderr, "[record] saved: %s (%s)\n", g_record_path.c_str(), reason);
    enforce_file_limit_locked();
}

/** @brief 用当前关键帧 AU 建流并打开输出文件；调用前必须已持锁。 */
bool open_muxer_locked(const uint8_t *data, size_t len, int64_t pts90k, bool hevc)
{
    const std::vector<uint8_t> extradata = collect_parameter_sets(data, len, hevc);
    if (extradata.empty())
    {
        fprintf(stderr, "[record] no parameter sets in first key frame, waiting next\n");
        return false;
    }

    if (avformat_alloc_output_context2(&g_record_ctx, nullptr, "mpegts",
                                       g_record_path.c_str()) < 0 || !g_record_ctx)
    {
        fprintf(stderr, "[record] alloc output context failed\n");
        g_record_ctx = nullptr;
        return false;
    }

    g_record_stream = avformat_new_stream(g_record_ctx, nullptr);
    if (!g_record_stream)
    {
        fprintf(stderr, "[record] create stream failed\n");
        close_muxer_locked();
        return false;
    }

    AVCodecParameters *par = g_record_stream->codecpar;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    par->extradata = static_cast<uint8_t *>(
        av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!par->extradata)
    {
        fprintf(stderr, "[record] alloc extradata failed\n");
        close_muxer_locked();
        return false;
    }
    memcpy(par->extradata, extradata.data(), extradata.size());
    par->extradata_size = static_cast<int>(extradata.size());
    g_record_stream->time_base = AVRational{1, 90000};

    if (avio_open(&g_record_ctx->pb, g_record_path.c_str(), AVIO_FLAG_WRITE) < 0)
    {
        fprintf(stderr, "[record] cannot open %s\n", g_record_path.c_str());
        close_muxer_locked();
        return false;
    }
    if (avformat_write_header(g_record_ctx, nullptr) < 0)
    {
        fprintf(stderr, "[record] write header failed\n");
        close_muxer_locked();
        return false;
    }

    g_base_pts = pts90k;
    g_last_rel_pts = -1;
    g_write_warned = false;
    fprintf(stderr, "[record] muxer started: %s (codec=%s)\n",
            g_record_path.c_str(), hevc ? "H.265" : "H.264");
    return true;
}

} // namespace

int record_writer_init(const char *dir)
{
    std::lock_guard<std::mutex> lock(g_record_mutex);
    close_muxer_locked();
    g_recording = false;

    std::string candidate = (dir && dir[0]) ? dir : RECORD_DEFAULT_DIR;
    if (!ensure_dir(candidate))
    {
        // Flash 挂载点不可用时退到当前目录，避免录像功能整体失效。
        fprintf(stderr, "[record] %s unavailable: %s; fallback to ./records\n",
                candidate.c_str(), strerror(errno));
        candidate = "./records";
    }
    g_record_ready = ensure_dir(candidate);
    g_record_dir = candidate;
    if (!g_record_ready)
    {
        fprintf(stderr, "[record] no writable record directory\n");
        return -1;
    }
    enforce_file_limit_locked();
    fprintf(stderr, "[record] output directory: %s\n", g_record_dir.c_str());
    return 0;
}

void record_writer_deinit(void)
{
    std::lock_guard<std::mutex> lock(g_record_mutex);
    if (g_recording || g_record_ctx)
        finish_recording_locked("program exit");
    g_record_ready = false;
}

int record_writer_begin(void)
{
    std::lock_guard<std::mutex> lock(g_record_mutex);
    if (g_recording)
        return -1;
    if (!g_record_ready)
        return -2;

    close_muxer_locked();

    const time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char name[64];
    strftime(name, sizeof(name), "record_%Y%m%d_%H%M%S.ts", &tm_now);
    g_record_path = g_record_dir + "/" + name;

    g_recording = true;
    g_begin_time = std::chrono::steady_clock::now();
    g_base_pts = -1;
    g_last_rel_pts = -1;
    fprintf(stderr, "[record] begin requested: %s\n", g_record_path.c_str());
    return 0;
}

int record_writer_end(void)
{
    std::lock_guard<std::mutex> lock(g_record_mutex);
    if (!g_recording)
        return -1;
    finish_recording_locked("manual stop");
    return 0;
}

int record_writer_is_recording(void)
{
    std::lock_guard<std::mutex> lock(g_record_mutex);
    return g_recording ? 1 : 0;
}

int record_writer_current_file(char *buf, size_t size)
{
    if (!buf || size == 0)
        return -1;
    std::lock_guard<std::mutex> lock(g_record_mutex);
    if (!g_recording || g_record_path.size() + 1 > size)
        return -1;
    memcpy(buf, g_record_path.c_str(), g_record_path.size() + 1);
    return 0;
}

unsigned int record_writer_elapsed_ms(void)
{
    std::lock_guard<std::mutex> lock(g_record_mutex);
    if (!g_recording)
        return 0;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_begin_time).count();
    return static_cast<unsigned int>(elapsed);
}

void record_writer_write_access_unit(const uint8_t *data, size_t len,
                                     int64_t pts90k, int is_idr, int is_hevc)
{
    if (!data || len == 0)
        return;

    std::lock_guard<std::mutex> lock(g_record_mutex);
    if (!g_recording)
        return;

    // 超时自动收尾，防止长时间录像占满存储。
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - g_begin_time).count();
    if (elapsed >= RECORD_MAX_SECONDS)
    {
        finish_recording_locked("max duration reached");
        return;
    }

    if (!g_record_ctx)
    {
        // 必须等关键帧，保证文件从可独立解码的位置开始。
        if (!is_idr)
            return;
        if (!open_muxer_locked(data, len, pts90k, is_hevc != 0))
            return;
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

    int64_t rel = pts90k - g_base_pts;
    if (rel < 0)
        rel = 0;
    pkt->pts = rel;
    pkt->dts = rel;
    pkt->duration = (g_last_rel_pts >= 0 && rel > g_last_rel_pts)
                        ? (rel - g_last_rel_pts) : 3600;
    g_last_rel_pts = rel;
    pkt->stream_index = g_record_stream->index;
    if (is_idr)
        pkt->flags |= AV_PKT_FLAG_KEY;

    const int ret = av_interleaved_write_frame(g_record_ctx, pkt);
    av_packet_free(&pkt);
    if (ret < 0 && !g_write_warned)
    {
        fprintf(stderr, "[record] write frame failed: %d\n", ret);
        g_write_warned = true;
    }
}
