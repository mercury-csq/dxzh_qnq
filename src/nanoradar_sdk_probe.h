/**
 * @file nanoradar_sdk_probe.h
 * @brief Nanoradar 配置、RS485 半双工桥接和雷视融合生命周期。
 * @details 声明所属模块的接口、状态及资源约定；实现细节见对应源文件。
 */

#ifndef NANORADAR_SDK_PROBE_H
#define NANORADAR_SDK_PROBE_H

#include <string>
#include <vector>

#include "NanoradarSDK.hpp"

// 验证NanoradarSDK是否可用
/**
 * @brief 验证NanoradarSDK是否可用
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool verify_nanoradar_sdk();

// 程序启动时加载 NanoradarSDK 配置
/**
 * @brief 程序启动时加载 NanoradarSDK 配置
 * @return 条件表达式 load_nanoradar_config() 的布尔结果。
 */
bool initialize_nanoradar_sdk();

// 启动 NanoradarSDK 串口接收服务
/**
 * @brief 启动 NanoradarSDK 串口接收服务
 * @return 条件表达式 ensure_nanoradar_fusion_started() 的布尔结果。
 */
bool nanoradar_fusion_start();

// 合并雷达和AI结果
/**
 * @brief 合并雷达和AI结果
 * @param ai_list AI 目标集合或雷视融合结果，内容由对应 SDK/协议结构定义。
 * @param input_image_path 配套图像路径，用于融合、告警关联或结果落盘。
 * @param result_image_path 配套图像路径，用于融合、告警关联或结果落盘。
 * @param fusion_result AI 目标集合或雷视融合结果，内容由对应 SDK/协议结构定义。
 * @return 成功完成该操作或满足查询条件时返回 true；失败或不满足时返回 false。
 */
bool nanoradar_fusion_merge(const std::vector<AIInformation> &ai_list,
                            const std::string &input_image_path,
                            const std::string &result_image_path,
                            RadarAndAIMergeResult *fusion_result = NULL);

// 停止雷达和AI融合服务
/**
 * @brief 停止雷达和AI融合服务
 */
void nanoradar_fusion_stop();

#endif
