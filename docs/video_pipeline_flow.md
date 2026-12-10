# 视频处理流程详解（含时序图）

本文描述 `dxzh_qnq` 从 RTSP 拉流到主站 RTP 输出的完整链路，覆盖启动、单帧处理、推流、背压、异常处理和资源释放。代码引用中的路径均相对于仓库根目录。

---

## 1. 总体架构

```mermaid
flowchart LR
    CAM[RTSP 摄像机] -->|av_read_frame| RQ[AVPacket 有界队列<br/>容量 512]
    RQ -->|av_parser_parse2| AU[完整 AU]
    AU -->|ss_mpi_vdec_send_stream| VDEC[MPP VDEC 硬解码]
    VDEC -->|sys_bind| VPSS[MPP VPSS 用户通道]
    VPSS -->|mmap_cached + flush| FRAME[AVFrame NV21<br/>零拷贝借用]
    FRAME --> AI[YOLO 推理线程<br/>按帧步长抽帧]
    AI --> DRAW[框缓存]
    DRAW --> FRAME2[当前帧叠加<br/>AI 框/水印/雷达]
    FRAME2 --> PHOTO[PhotoManager<br/>JPEG 抓拍]
    FRAME2 --> VENC[MPP VENC]
    VENC -->|venc_get_stream 组 AU| OUT{码流分发}
    OUT --> LRTSP[本地 RTSP 会话]
    OUT --> RTP[RTP UDP/TCP worker]
    OUT --> HLS[HLS 转封装<br/>/tmp/hls 分片]
    OUT --> FLV[HTTP-FLV<br/>内置 8080 服务]
    HLS --> LT[lighttpd 静态托管]
    LT --> WEBH[网页 hls.js 预览]
    FLV --> WEBF[网页 mpegts.js 低延迟预览]
    LRTSP --> WEB[网页预览客户端]
    RTP --> MASTER[主站解码]
```

设计要点：

- **一帧一生命周期**：从 `ss_mpi_vpss_get_chn_frame` 到 `mpp_decoder_release_frame`，VPSS buffer 只在本次循环内有效；
- **AI 与编码解耦**：推理在独立线程，主循环只负责提交和绘制缓存结果；
- **同一帧三路一致**：本地 RTSP、主站 RTP、JPEG 抓拍都来自同一个已叠加的 `dec_frame`；
- **全链路背压**：RTSP 队列、VENC 在途帧、RTP 任务队列都有上限，满了丢帧而不是无限堆积。

---

## 2. 启动时序

```mermaid
sequenceDiagram
    autonumber
    participant MAIN as 主程序 main.cpp
    participant ONVIF as OnvifManager
    participant UDP as MessageHandler
    participant VP as VideoPipeline
    participant FF as FFmpeg
    participant MPP as MPP/VENC/VDEC/VPSS
    participant AI as InferWorker

    MAIN->>ONVIF: init() 发现设备并解析 Profile / RTSP URL
    MAIN->>UDP: initFromConfig(20010)
    MAIN->>VP: configureRtp(tcp, dest_ip, dest_port, ssrc)
    MAIN->>VP: run(rtsp_url)
    VP->>FF: avformat_network_init()
    VP->>FF: rtsp_pull_stream() / avformat_open_input + find_stream_info
    FF-->>VP: codecpar + video_stream_index
    VP->>FF: av_parser_init(codec_id)
    VP->>MPP: video_pipeline_initialize_hardware()
    MPP->>MPP: VENC/VB pool 初始化
    MPP->>MPP: VDEC create + start_recv_stream
    MPP->>MPP: VPSS create_grp + start_grp + set_chn_attr
    MPP->>MPP: ss_mpi_sys_bind(VDEC, VPSS)
    MPP->>MPP: ACL 推理初始化 + open_encoder
    VP->>AI: yolov8_infer_worker_start()
    AI->>AI: 分配双缓冲 NV21 帧 / 创建线程
    VP->>FF: 启动 RTSP 拉包线程
    VP-->>MAIN: 进入主循环
```

对应代码：

| 步骤 | 位置 |
|---|---|
| 构造管线与 hooks | `src/main.cpp` L1490-L1508 |
| RTP 配置 | `src/main.cpp` L1517 |
| RTSP 建链 | `src/video_pipeline.cpp` L242-L258 |
| 硬件初始化 | `src/video_pipeline_internal.cpp` L904-L953 |
| 推理线程 | `src/video_pipeline_internal.cpp` L1052-L1082 |

---

## 3. 单帧处理时序

```mermaid
sequenceDiagram
    autonumber
    participant RT as RTSP 拉包线程
    participant Q as 包队列
    participant LOOP as 主循环
    participant VD as VDEC
    participant VP as VPSS
    participant AI as 推理线程
    participant VENC as VENC
    participant RTP as RTP worker
    participant LR as 本地 RTSP
    participant PH as PhotoManager

    loop 每一帧
        RT->>Q: av_read_frame 入队（满则清空并等 IDR）
        LOOP->>Q: rtsp_packet_queue_pop
        LOOP->>LOOP: av_parser_parse2 拆 AU
        LOOP->>VD: ss_mpi_vdec_send_stream(50ms)
        LOOP->>VP: ss_mpi_vpss_get_chn_frame(0ms)
        VP-->>LOOP: phys_addr
        LOOP->>LOOP: mmap_cached + flush_cache 转 AVFrame
        opt 到达抽帧步长
            LOOP->>AI: 提交 pending_frame（双缓冲）
            AI->>AI: ACL 推理 + postprocess_and_draw
        end
        LOOP->>LOOP: 画缓存框 / 水印 / 雷达融合
        opt 周期或请求抓拍
            LOOP->>PH: capture(dec_frame) → JPEG
            PH-->>LOOP: PhotoItem
            LOOP->>LOOP: msg_handler.start_photo_transfer
        end
        LOOP->>VENC: venc_drain_stream_once()
        LOOP->>VENC: venc_get_aligned_vb_blk + mmap + memcpy
        LOOP->>VENC: ss_mpi_venc_send_frame(100ms)
        LOOP->>VENC: ss_mpi_venc_get_stream(100ms)
        VENC-->>LOOP: ot_venc_pack[]
        LOOP->>LR: push_local_rtsp(AU)
        LOOP->>RTP: push_rtp(AU, timestamp90k)
        LOOP->>VP: release_chn_frame + munmap
    end
```

---

## 4. 阶段详解

### 4.1 RTSP 拉流

- 入口：`rtsp_pull_stream()`（`src/video_pipeline_internal.cpp` L285 起）。完成 `avformat_open_input`、`avformat_find_stream_info`，取视频流索引，然后启动拉包线程。
- 拉包线程：`av_read_frame()` 循环，失败后最多重试 30 次（每次 10ms），退出请求通过 `interrupt_callback` 打断阻塞。
- 入队规则：
  - 非视频流包立即释放；
  - 队列达到 512 个包时清空全部旧包，置 `drop_until_keyframe=1`；
  - 丢弃关键帧之前的 P/B 帧，直到新的 IDR 到达，避免缺参考帧花屏。
- 时间基准：无 PTS 时使用递增 `stream_seq`，保证 VDEC 输出帧仍有单调时间参考。

### 4.2 解封装与拆 AU

`mpp_decode_frame()`（L528-L625）：

1. `rtsp_packet_queue_pop` 取一个 AVPacket（带条件变量等待）；
2. `av_parser_parse2` **循环**消费，因为一个网络包不等于一个完整帧；
3. 每个完整 AU 拷贝到独立 `AVPacket`，计算 `mpp_pts`；
4. `ss_mpi_vdec_send_stream(50ms)`，`end_of_frame=TRUE`、`need_display=TRUE`；
5. 发送失败仅打印前 5 次和每 100 次，并 `ss_mpi_vdec_query_status` 输出解码器状态。

### 4.3 硬解码与 VPSS 取帧

- VDEC 与 VPSS 通过 `ss_mpi_sys_bind` 直连，应用层不调用 `vdec_get_frame`；
- `mpp_decoder_get_frame()` 使用 **0ms 超时**从 VPSS 用户通道取帧：
  - `ss_mpi_vpss_get_chn_frame`；
  - `ss_mpi_sys_mmap_cached` 映射 Y/UV 平面；
  - `ss_mpi_sys_flush_cache` 使 CPU 读到硬件最新数据；
  - 填 `AVFrame`（NV21），**只借地址不拷贝**。
- 取不到帧时返回 0，主循环 `usleep(1000)` 后继续，不忙等。

### 4.4 AI 推理

- 主循环按 `AI_INFERENCE_FRAME_STRIDE` 抽帧，不处理每一帧；
- `yolov8_infer_frame` 把当前帧复制到 `worker->pending_frame`，`pthread_cond_signal` 唤醒工作线程；
- 工作线程启动时先 `video_pipeline_platform_set_acl_device()` 绑定 ACL 上下文，退出时 reset；
- 工作线程流程：`video_pipeline_platform_run_inference` → `video_pipeline_platform_postprocess_and_draw`，检测框写入缓存；
- 主线程下一次循环用 `yolov8_draw_cached_rects` 把缓存框画到新帧，实现"推理落后一帧但编码不阻塞"。

### 4.5 叠加与抓拍

叠加顺序（`src/video_pipeline.cpp` L338-L343）：

1. `yolov8_draw_cached_rects`：上一轮 AI 框；
2. `draw_device_status_watermark`：4G 信号、电量等 OSD；
3. `handle_ai_detection_capture`：3/5 命中确认 → 雷达融合 → JPEG 抓拍 → A7H 告警；
4. `draw_fusion_overlay_results`：雷达测距/坐标文字（若本轮抓拍已融合则跳过）。

抓拍两种触发：

| 类型 | 触发条件 | 处理 |
|---|---|---|
| 周期抓拍 | `photo_interval_ms > 0` 且到达时间 | `PhotoManager::capture` |
| 主站请求 | `VideoPhotoRequest.pending` | `capture` → `pop_photo` → `start_photo_transfer(channel, preset)` |

JPEG 编码使用 FFmpeg **MJPEG** 编码器：`sws_scale` 转 YUV420P → `avcodec_send_frame` / `avcodec_receive_packet`。

### 4.6 编码

`yolov8_encode_and_push_frame()`（L2221 起）：

1. 首次调用时惰性初始化 VENC 通道（`venc_push_yuv420_frame`）；
2. `venc_drain_stream_once` 先排空上一批码流；
3. **背压**：`pending_vb_count >= 2` 时直接丢当前帧，日志 `VENC input full`；
4. `venc_get_aligned_vb_blk` 从 VENC 专用 VB 池取对齐 buffer；
5. `ss_mpi_sys_mmap_cached` 映射后按 stride 拷贝：
   - NV12 → `OT_PIXEL_FORMAT_YUV_SEMIPLANAR_420`；
   - NV21 → `OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420`；
   - YUV420P → 逐行拷贝并交换 U/V 顺序；
6. 设置 `time_ref/pts`（按编码帧率换算）→ `ss_mpi_venc_send_frame(100ms)`。

### 4.7 码流重组与分发

`venc_drain_stream_once()`（L1731-L1845）：

1. `ss_mpi_venc_query_status`，`cur_packs == 0` 直接返回；
2. `ss_mpi_venc_get_stream(100ms)` 取一批 pack；
3. 按 pack 遍历：
   - 过滤 SEI 等辅助 NALU；
   - `venc_append_pack_to_au` 拼接 AU，同时缓存 SPS/PPS/VPS；
   - `is_frame_end` 时输出一个完整 AU；
4. 计算 90kHz 时间戳：`timestamp90k = pts_us * 9 / 100`；
5. 同一 AU 分别送：
   - `video_pipeline_platform_push_local_rtsp`（网页预览）；
   - `video_pipeline_platform_push_rtp`（主站 RTP）；
   - `hls_writer_write_access_unit`（HLS 分片，写入 `/tmp/hls`，由 lighttpd 托管）；
   - `flv_stream_write_access_unit`（HTTP-FLV 标签，内置 8080 端口低延迟推流）；
6. `ss_mpi_venc_release_stream` 归还 pack。

### 4.8 RTP 发送

`video_rtp_push_access_unit()`（`src/video_pipeline_rtp.cpp` L1568 起）：

1. 缓存参数集，`is_idr` 时补齐缺失的 SPS/PPS/VPS；
2. TCP 模式未建链、或对端背压时直接丢弃；
3. 队列上限 12 帧，满则清空并进入 `waiting_for_idr`，只放行下一个 IDR；
4. worker 线程按 1200 字节切片，`build_rtp_packet` 生成 12 字节 RTP 头（PT 96=H.264、98=H.265，marker 标记末片）；
5. 传输方式：
   - UDP：首次发送时按出口网卡懒创建 socket；
   - TCP：非阻塞握手 + 候选 socket + 指数退避重连 + RFC4571 长度前缀 + 部分写续传；
6. 连续零进展会重建 TCP 连接，并主动请求编码器产生 IDR（最小间隔 500ms）。

---

## 5. 线程模型

| 线程 | 入口 | 职责 | 阻塞点 |
|---|---|---|---|
| 主线程 | `VideoPipeline::run` | 解码、取帧、叠加、抓拍、编码、统计 | `venc_send_frame` 100ms、`venc_get_stream` 100ms |
| RTSP 拉包 | `rtsp_packet_reader_thread` | `av_read_frame` → 队列 | 网络读取（可被 interrupt 打断） |
| 推理 | `yolov8_infer_worker_thread` | ACL 推理 + 后处理 | 条件变量等待新帧 |
| RTP worker | `rtp_worker_main` | 分包、UDP/TCP 发送、重连 | `poll` 100~200ms |
| 上传 | 消息模块内部 | 照片/文件 HTTP 上传 | socket 发送 |

---

## 6. 关键参数

| 参数 | 值 | 位置 | 说明 |
|---|---|---|---|
| RTSP 包队列容量 | 512 | `video_pipeline_internal.h` L42 | 满则清空并等 IDR |
| VENC 在途帧上限 | 2 | `video_pipeline_internal.cpp` L2259 | 超过丢帧 |
| RTP 任务队列 | 12 | `video_pipeline_rtp.cpp` L64 | 只吸收短时峰值 |
| RTP MTU | 1200 字节 | L60 | 单包负载上限 |
| TCP 建链超时 | 2000ms | L66 | 单次握手 |
| TCP 重试间隔/退避上限 | 300ms / 10000ms | L68/L72 | 黑洞网络 |
| TCP 空闲超时 | 2000ms | L80 | 无发送进展 |
| IDR 请求最小间隔 | 500ms | L88 | 抑制码率峰值 |
| 码率 | 2304kbps（AVBR） | L90/L92 | 4G 链路 |

---

## 7. 异常与背压

| 场景 | 表现 | 处理 |
|---|---|---|
| RTSP 读失败 | `av_read_frame < 0` | 10ms 后重试，连续 30 次失败退出主循环，由 supervisor 拉起 |
| 队列积压 | `rtsp_queue` 持续升高 | 清空队列、等关键帧，日志 `dropped` |
| 解码发送失败 | `send AU failed` | 计数告警，每 100 次打印状态 |
| VPSS 无帧 | `OT_ERR_VPSS_BUF_EMPTY` | 返回 0，主循环 1ms 后重试 |
| VENC 输入满 | `pending_vb_count >= 2` | 丢当前帧，不阻塞 |
| VENC 发送失败 | `VENC push failed ret=` | 计数，前 5 次和每 100 次打印 |
| RTP 队列溢出 | `rtp_queue_overflow_count` | 清空队列、等 IDR |
| TCP 对端不读 | 发送零进展 | 标记背压、停发 P 帧、必要时重建连接 |
| 雷达旧数据 | 超过 3s 快照不变 | 跳过融合，退化为纯 AI 抓拍 |

---

## 8. 资源释放顺序

主循环退出后按固定顺序清理（`src/video_pipeline.cpp` L429-L451）：

```mermaid
flowchart TD
    A[退出主循环] --> B[rtsp_packet_queue_stop<br/>停拉包线程并清队列]
    B --> C[yolov8_infer_worker_stop<br/>停推理线程]
    C --> D[video_pipeline_cleanup_hardware]
    D --> D1[sys_unbind VDEC-VPSS]
    D1 --> D2[vpss_disable_chn / stop_grp]
    D2 --> D3[vdec_stop_recv_stream / destroy_chn]
    D3 --> D4[venc_stop_chn / free_encoder]
    D4 --> D5[infer_deinit / ACL 释放]
    D5 --> E[av_parser_close]
    E --> F[av_frame_free]
    F --> G[avcodec_free_context]
    G --> H[avformat_close_input]
    H --> I[avformat_network_deinit]
```

顺序原则：**先停生产者，再停消费者，最后释放硬件与 FFmpeg 上下文**，避免线程仍在使用已释放的 frame/parser。

---

## 9. 日志与排障

周期性统计（每 5 秒）：

```
[video] fps=25.0 frames=125 stage_ms{decode=1.2 business=3.4 encode=2.1}
        max_ms{8,15,12} rtsp_queue=3 rtsp_dropped=0 venc_pending=1 errors=0
```

| 字段 | 含义 | 异常判断 |
|---|---|---|
| `fps` | 实际处理帧率 | 明显低于源码率 → 编码/网络阻塞 |
| `decode` | 解封装 + 送 VDEC 耗时 | 持续升高 → 队列积压 |
| `business` | 叠加/抓拍/业务耗时 | 尖峰 → JPEG 或雷达融合慢 |
| `encode` | VENC 发送+取流耗时 | 接近 100ms → 编码器背压 |
| `rtsp_queue` | 待解码包数 | 长期接近 512 → 解码跟不上 |
| `venc_pending` | 在途 VB 数 | 频繁为 2 → 丢帧 |
| `errors` | VENC 推送失败累计 | 持续增长 → 码流通道异常 |

常用辅助日志：

- `[mpp-dec] status ...`：VDEC 收流/解码/错误计数；
- `[RTP] first IDR ready ... ms after TCP connected`：TCP 建链后首帧时延；
- `[NanoradarSDK] radar targets unchanged for ... ms`：雷达数据过期。
