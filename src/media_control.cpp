/**
 * @file media_control.cpp
 * @brief 网页抓拍与录像的业务实现。
 * @details 抓拍采用“请求-等待”模式：socket 线程只登记请求，真正的 JPEG 编码仍在视频主循环里完成，
 *          避免在 socket 线程中重复获取帧或阻塞编码线程；录像只切换录像器状态。
 */

#include "media_control.h"

#include "photo_manager.h"
#include "record_writer.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace
{
/** @brief 抓拍等待视频帧的最长时间，超过则判定视频链路未在出图。 */
constexpr int SNAPSHOT_TIMEOUT_MS = 2500;

std::mutex g_snapshot_mutex;
std::condition_variable g_snapshot_cv;
std::atomic<bool> g_snapshot_pending{false};
bool g_snapshot_done = false;
bool g_snapshot_ok = false;
std::string g_snapshot_result;

/** @brief 组装一行响应；message 内不允许出现 '&'，否则 CGI 解析会截断。 */
std::string make_response(const char *status, const std::string &message)
{
    return std::string("status=") + status + "&message=" + message;
}

/** @brief 请求一次抓拍并等待视频主循环完成。 */
std::string do_snapshot()
{
    std::unique_lock<std::mutex> lock(g_snapshot_mutex);
    if (g_snapshot_pending.load())
        return make_response("error", "上一次抓拍尚未完成");

    g_snapshot_done = false;
    g_snapshot_ok = false;
    g_snapshot_result.clear();
    g_snapshot_pending.store(true);

    const bool finished = g_snapshot_cv.wait_for(
        lock, std::chrono::milliseconds(SNAPSHOT_TIMEOUT_MS),
        [] { return g_snapshot_done; });

    if (!finished)
    {
        g_snapshot_pending.store(false);
        return make_response("error", "抓拍超时，视频链路未出图");
    }

    if (!g_snapshot_ok)
        return make_response("error", g_snapshot_result.empty() ? "抓拍失败" : g_snapshot_result);
    return make_response("success", "已保存 " + g_snapshot_result);
}

/** @brief 处理录像开始/停止/状态查询。 */
std::string handle_record(const std::string &action)
{
    if (action == "record_start")
    {
        const int rc = record_writer_begin();
        if (rc == 0)
            return make_response("success", "开始录像，最长 300 秒自动停止");
        if (rc == -1)
            return make_response("error", "已在录像中");
        return make_response("error", "录像目录不可用");
    }

    if (action == "record_stop")
    {
        if (record_writer_end() != 0)
            return make_response("error", "当前未在录像");
        return make_response("success", "录像已保存");
    }

    // record_status：网页切回预览页时用它同步按钮状态。
    if (!record_writer_is_recording())
        return make_response("success", "未在录像");

    char path[256] = {0};
    (void)record_writer_current_file(path, sizeof(path));
    const unsigned int seconds = record_writer_elapsed_ms() / 1000U;
    char text[320];
    snprintf(text, sizeof(text), "录像中 %us %s", seconds, path);
    return make_response("success", text);
}

} // namespace

void media_control_on_video_frame(AVFrame *frame)
{
    // 快路径：绝大多数帧无需进入临界区。
    if (!g_snapshot_pending.load() || !frame)
        return;

    PhotoItem item = {};
    const int rc = PhotoManager::instance().capture_item(frame, item, true);
    if (item.data)
        free(item.data);

    {
        std::lock_guard<std::mutex> lock(g_snapshot_mutex);
        g_snapshot_ok = (rc == 0);
        g_snapshot_result = (rc == 0) ? item.local_path : "JPEG 编码失败";
        g_snapshot_done = true;
        g_snapshot_pending.store(false);
    }
    g_snapshot_cv.notify_all();

    if (rc == 0)
        fprintf(stderr, "[media] web snapshot saved: %s\n", item.local_path.c_str());
}

std::string media_control_handle(const std::string &action, const std::string &params)
{
    (void)params;

    if (action == "snapshot")
        return do_snapshot();
    if (action == "record_start" || action == "record_stop" || action == "record_status")
        return handle_record(action);

    // 云台本体动作仍未接入底层，保持原有提示。
    return make_response("pending", "通道已连通，" + action + " 的底层控制待接入");
}
