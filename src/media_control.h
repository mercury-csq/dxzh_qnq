/**
 * @file media_control.h
 * @brief 网页抓拍/录像动作的业务层实现：抓拍需要视频主循环提供当前帧，录像直接操作录像器。
 */

#ifndef MEDIA_CONTROL_H
#define MEDIA_CONTROL_H

#include <string>

extern "C" {
#include <libavutil/frame.h>
}

/**
 * @brief 视频主循环每帧调用，用于完成待处理的网页抓拍请求。
 * @param frame 已完成业务叠加的当前帧。
 * @note 无待处理请求时只做一次原子判断即返回，不影响编码帧率。
 */
void media_control_on_video_frame(AVFrame *frame);

/**
 * @brief 云台本地通道的统一动作分发入口。
 * @param action 已由 PtzControl 白名单校验的动作名。
 * @param params 原始请求串，形如 "action=snapshot"。
 * @return 一行 "status=xxx&message=yyy" 响应；未实现的动作保持 pending。
 */
std::string media_control_handle(const std::string &action, const std::string &params);

#endif // MEDIA_CONTROL_H
