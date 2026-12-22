# Hi3519DV500 ONVIF 智能视频终端

本项目运行在 HiSilicon Hi3519DV500 平台，负责发现并控制 ONVIF 摄像机、拉取 RTSP 视频、使用 MPP 完成硬件解码和 H.264 编码、调用 YOLOv8 离线模型推理，并将叠加检测框及设备状态水印后的画面发布为本地 RTSP 流。程序同时通过自定义 UDP 协议与主站通信，支持设备联络、校时、配置、心跳、拍照上传及按需 RTP 视频上送。

当前程序是面向固定设备环境的嵌入式应用，不是通用命令行工具。主站地址、端口、平台通信网卡和设备编号由 `udp_online.conf` 配置；模型路径等参数仍主要固化在代码中。

## 快速开始

### 文档导航

- [系统架构](#系统架构)：了解 ONVIF、视频、AI、UDP、照片和硬件模块之间的关系。
- [视频处理流程详解](docs/video_pipeline_flow.md)：带时序图的拉流、解码、AI、编码与推流全过程。
- [构建环境](#构建环境)：准备 SDK、交叉编译器并生成 AArch64 程序。
- [目标机部署](#目标机部署)：准备模型、字库、动态库、配置文件和设备权限。
- [启动流程](#启动流程)：确认程序实际的初始化顺序及依赖关系。
- [自定义 UDP 协议](#自定义-udp-协议)：查看帧格式、控制字和 RTP 视频上送协议。
- [文件接收与升级接口](#文件接收与升级接口)：部署 supervisor、Web CGI 和远程升级链路。
- [常见故障](#常见故障)：按日志和现象定位网络、RTSP、RTP、4G 和模型问题。

### 最短构建路径

以下命令必须在本目录执行，生成的是 AArch64 目标文件：

```bash
make clean
make -j4
```

如果 SDK 不在 Makefile 的默认路径，使用 `SDK_ROOT` 覆盖：

```bash
make clean
make -j4 SDK_ROOT=/path/to/Hi3519DV500_SDK_V2.0.2.0_MPP_Sample
```

构建结果主要包括：

```text
build/dxzh_qnq       # 主程序
build/lib/             # Nanoradar、音频等运行时依赖
```

构建阶段只能证明交叉编译和链接完成；模型、HZK16 字库、摄像机网络、GPIO、串口、MPP/NPU 驱动和目标板权限仍需在设备上验证。

### 最短运行路径

目标板上建议保持程序工作目录不变，因为模型、字库、认证和部分接收文件使用相对路径：

```bash
cd /opt/sample/svp
./dxzh_qnq
```

首次运行前至少准备：

1. `data/model/yolov8.om`：与当前 YOLO 后处理输出节点和类别顺序匹配的离线模型。
2. `HZK16`：中文水印所需的 GB2312 16x16 字库。
3. `rtsp_auth.conf`：摄像机账号和密码；不存在时程序会创建默认文件，生产环境应立即修改。
4. `udp_online.conf`：主站地址、端口、通信网卡和设备编号；不存在时程序会按默认值创建。
5. `/opt/sample/svp/SPC865_config.json`：现场标定后的雷达配置；不存在时 Nanoradar 适配层会生成默认模板，但不能替代现场标定。

程序退出使用 `SIGINT` 或 `SIGTERM`。不要从标准输入等待退出，也不要同时手动启动第二个 `dxzh_qnq` 实例；使用 supervisor 时应通过 [scripts/S99dxzh_qnq](scripts/S99dxzh_qnq) 或 Web CGI 控制生命周期。

## 主要功能

- 通过 WS-Discovery 自动发现 ONVIF 摄像机。
- 获取摄像机 Profile 及 RTSP 地址，并缓存发现结果。
- 支持 H.264/H.265 RTSP 输入，固定使用 RTSP over TCP 拉流。
- 使用 HiSilicon MPP 完成视频硬件解码、VPSS 取帧和 H.264 硬件编码。
- 使用 HiSilicon SVP NPU/ACL 加载 `yolov8.om` 执行异步推理。
- 绘制鸟类检测框、中文类别名称和置信度。
- 通过 `/dev/ttyUSB0` 发送 `AT+CSQ` 获取真实 4G 信号强度。
- 程序启动时查询一次 SIM 卡 ICCID，并输出到运行日志。
- 在输出 YUV 帧上绘制“电量:6.5V 信号:xx%”中文水印。
- 发布本地 RTSP 流：`rtsp://<设备IP>:554/live0`。接受主站 `89H` 视频请求后关闭该服务。
- 根据主站 `89H` 指令，通过 UDP 或 TCP 发送 H.264 RTP。
- 支持立即拍照、周期拍照、JPEG 本地保存、分包上传和丢包补传。
- 支持 `F0H` 至 `F3H` 接收 BIN 程序和 `.om` 模型文件，支持缺包检测与补传。
- 支持 `00H`、`01H`、`02H`、`03H`、`05H`、`08H`、`82H` 至 `8AH`、`F0H` 至 `F3H` 控制字。

## ONVIF 原理与流程

ONVIF 这部分的作用，是让设备在不知道摄像机固定地址的情况下，先自动发现摄像机，再拿到媒体和 RTSP 能力，最后把这些能力缓存起来，供后续启动和控制使用。当前实现集中在 [src/onvif_manager.cpp](src/onvif_manager.cpp) 中，主程序只负责调用入口和接收结果。

### 1. 核心目标

ONVIF 不是单一接口，而是一套围绕“发现、描述、控制、取流”的标准化流程。当前程序把它拆成四步：

1. 先用 WS-Discovery 找到摄像机的设备服务地址。
2. 再通过 SOAP 获取设备能力和媒体能力。
3. 从媒体能力中解析 RTSP 地址，并对摄像机进行认证。
4. 将 Profile Token、RTSP URL 缓存在本地，减少每次启动都重新探测的耗时。

### 2. 工作链路

ONVIF 相关链路可以概括为：

```text
eth0 多播探测
  -> WS-Discovery Probe
  -> 获取 device_service/xaddr
  -> SOAP GetCapabilities
  -> 解析 Media / Device 能力
  -> 解析 Profile Token
  -> 获取 RTSP URI
  -> 保存上下文缓存
  -> 后续直接读取缓存并恢复
```

这条链路的意义是：设备第一次启动时完成发现和建链，后续启动尽量直接复用缓存，只有缓存失效或摄像机变化时才重新探测。

### 3. WS-Discovery 的原理

设备发现阶段使用的是 WS-Discovery 多播，目标地址是 `239.255.255.250:3702`。程序会从 `eth0` 发出 Probe 请求，等待摄像机返回包含 `XAddrs` 的响应。这个响应告诉程序：摄像机的 ONVIF Device Service 地址在哪里。

实现上，这一步的关键不是“知道摄像机 IP”，而是“先找到能提供 SOAP 服务的设备入口”。入口一旦找到，后续的媒体、录像等能力都能从这里逐级查询。

### 4. SOAP 能力查询的原理

拿到 device_service 地址后，程序使用 gSOAP 发起标准 ONVIF SOAP 请求，核心包括：

- `GetCapabilities`：查询设备支持哪些能力，例如 Media 等；
- 媒体服务查询：找到可用于取流的媒体服务地址；
- Profile 查询：拿到 Profile Token，后续取流要依赖它；
- RTSP URI 获取：最终拿到摄像机流地址。

如果设备返回的 RTSP 地址缺少认证字段，程序会用本地保存的账号密码补齐；如果正常地址获取失败，则会尝试海康兼容路径作为回退。

### 5. 认证原理

当前实现同时考虑了两类认证：

- WSSE UsernameTokenDigest：用于 SOAP 层认证；
- HTTP Digest 认证：用于部分设备在 RTSP 或 SOAP 请求中的 HTTP 认证场景。

程序会抓取 `WWW-Authenticate` 响应头，解析 `realm`、`nonce`、`qop` 等字段，再计算 Digest 响应值。这保证了面对不同厂商设备时，能够兼容更常见的 ONVIF 认证行为。

### 6. 上下文缓存原理

ONVIF 探测和能力查询是有成本的，所以程序会把关键上下文保存到 `/tmp/onvif_device_context.cache`，包括：

- `device_url`
- `profile_token`
- `rtsp_url`

启动时会优先读缓存，缓存有效就直接复用；缓存无效、缺失或者摄像机发生变化时，才重新探测并覆盖缓存。这个设计的目标是减少启动耗时，并避免每次都重复打 ONVIF 探测和 SOAP 请求。

### 7. RTSP 获取和回退原理

ONVIF 的最终目的之一是拿到可播放的视频流地址。程序会优先通过 ONVIF 媒体服务获取 RTSP URI；如果设备不完全符合预期，或者媒体接口响应异常，则会尝试海康风格的兼容回退路径。这样可以提高不同设备上的适配成功率。

### 8. 为什么要把 ONVIF 和后续视频链路分开

ONVIF 负责“发现和描述设备”，而视频解码、编码、RTP 上送负责“处理和转发图像”。两者分离的好处是：

- ONVIF 出问题时，不会直接破坏视频处理主循环；
- 视频链路出现卡顿时，ONVIF 的上下文缓存仍可保留；
- 设备换 IP、换 Profile 或换 RTSP 地址时，只需要更新 ONVIF 上下文，不必改动后面的编码和推流逻辑。

### 9. 代码层面的结构对应

- [src/onvif_manager.cpp](src/onvif_manager.cpp)：负责发现、认证、获取 Profile/RTSP 和上下文缓存；
- [src/main.cpp](src/main.cpp)：负责程序启动、调用 `OnvifManager`，并装配视频处理对象及平台业务适配；
- [src/video_pipeline.h](src/video_pipeline.h)：定义 RTSP 拉流、MPP 编解码、AI 处理和 RTP 控制的统一生命周期接口；
- [src/video_pipeline.cpp](src/video_pipeline.cpp)：实现视频处理对象的生命周期、RTSP 拉流主循环和业务帧处理；
- [src/video_pipeline_internal.h](src/video_pipeline_internal.h)：声明视频处理依赖的 RTSP、MPP、YOLO 和 RTP 内部适配接口；
- [src/video_pipeline_internal.cpp](src/video_pipeline_internal.cpp)：实现 RTSP 流发现、包队列、MPP 解码生命周期、YOLO 推理线程以及 VENC 输入/取流/访问单元拼接；
- [src/message_handler.cpp](src/message_handler.cpp)：负责主站自定义协议中的视频会话状态和异常回报。

### 10. 运行时建议

- 摄像机地址变化后，删除 `/tmp/onvif_device_context.cache`，避免复用旧上下文；
- 如果 ONVIF 初始化失败，优先检查网络、认证账号密码和摄像机是否支持对应的 Profile；

## 系统架构

```text
ONVIF 摄像机
    |  WS-Discovery / SOAP / RTSP over TCP（eth0）
    v
OnvifManager + FFmpeg 拉流线程
    |
    v
MPP VDEC -> VPSS -> AVFrame(NV21)
                       |
                       +-> YOLOv8 异步 NPU 推理 -> 缓存检测结果
                       |
                       +-> 检测框、中文标签、4G/电量水印
                       |        |
                       |        +-> PhotoManager -> JPEG -> 本地保存/85H 分包上传
                       |
                       v
                  MPP VENC(H.264)
                       |
                       +-> 本地 RTSP 服务 :554/live0
                       |
                       +-> RTP over UDP/TCP（eth1，89H 指定目标）

主站 <-> UdpComm(:20010, iface_name) <-> MessageHandler
                                     |
                                     +-> 配置、心跳、校时、拍照状态机
                                     +-> /dev/ttyUSB0 AT+CSQ
```

UDP 接收线程只负责校验和入队，分发线程负责业务回调；协议定时线程独立维护 `00H`、`01H` 和 `05H`，不依赖视频解码帧或 RTSP 推流状态。

推理线程处理独立的工作帧，主视频线程在最终输出帧上绘制缓存的检测结果和设备水印。拍照发生在全部叠加绘制之后，因此本地 JPEG 和上传照片也包含检测框及 4G/电量水印。编码使用 `yolov8_encode_and_push_frame()` 将 CPU 修改后的 YUV 数据复制到 VENC 缓冲区，使本地 RTSP 和主站 RTP 保留相同叠加内容。直接发送原始 MPP 解码帧会绕过这些 CPU 绘制内容。

## 模块说明

| 文件 | 职责 |
| --- | --- |
| `src/main.cpp` | 主程序、YOLO/RTP/本地 RTSP 平台适配和平台业务辅助函数 |
| `src/video_pipeline.cpp` | `VideoPipeline` 实现、RTSP 拉流主循环和业务帧处理 |
| `src/video_pipeline_internal.cpp` | RTSP 流发现、FFmpeg 中断处理、RTSP 包队列、MPP 解码生命周期、YOLO 推理线程和 VENC 编码/取流 |
| `src/video_pipeline_internal.h` | 视频内部适配类型、MPP 状态和跨文件接口声明 |
| `src/onvif_manager.cpp` | WS-Discovery、ONVIF SOAP 调用、RTSP 地址获取和上下文缓存 |
| `src/udp_comm.cpp` | UDP socket、设备帧校验、接收/分发线程和按控制字分发 |
| `src/message_handler.cpp` | 自定义协议业务、配置持久化、心跳/校时、照片上传、D4H/F0H-F3H 文件下载与接收状态机、视频会话和 4G 信号采集 |
| `src/file_processor.cpp` | 文件完整发布后的升级请求、音频 ZIP 校验/原子替换、BIN/OM 文件处理 |
| `src/photo_manager.cpp` | AVFrame 转 JPEG、本地照片管理和内存队列 |
| `src/gpio_control.cpp`、`src/gpio_control.h` | 通用 GPIO 电平控制：有效电平转换、状态缓存和错误日志；导出和输出方向由自启脚本配置 |
| `src/audio_alarm.cpp`、`src/audio_alarm.h` | 目标检测后的 AAC/MP3 音频告警、20 分钟次数限制、ADEC/AO 播放链路和音频重载 |
| `src/nanoradar_sdk_probe.cpp` | Nanoradar SDK 适配层：启动自检、融合配置、懒启动、融合调用及退出停止 |
| `soapC.cpp`、`soapClient.cpp`、`stdsoap2.cpp` 等 | gSOAP 生成代码及 WS-Security/WS-Addressing 支持 |
| `Makefile` | AArch64 交叉编译规则及 SDK、FFmpeg、OpenSSL、gSOAP 依赖配置 |

## 默认网络与运行参数

| 项目 | 当前值 | 代码位置/说明 |
| --- | --- | --- |
| ONVIF 发现网卡 | `eth0` | WS-Discovery 多播出口 |
| ONVIF 多播 | `239.255.255.250:3702` | 接收超时 8 秒 |
| 平台通信网卡 | `udp_online.conf` 的 `iface_name`（默认 `eth1`） | UDP 控制和 RTP 上送均使用该网卡 |
| 主站初始目标 | `udp_online.conf` 的 `target_ip:target_port` | 收到合法帧后自动学习实际来源 |
| 本地控制端口 | UDP `20010` | `main.cpp` 当前固定传入 `udp.initFromConfig(20010, ...)`，绑定 `iface_name` 对应地址 |
| 设备编号 | `udp_online.conf` 的 `device_id`（默认 ASCII `DXCSQ1`） | 帧中 6 字节为 `44 58 43 53 51 31` |
| 摄像机账号 | `rtsp_auth.conf` 中的 `user` | 文件不存在时默认为 `admin` |
| 摄像机密码 | `rtsp_auth.conf` 中的 `pass` | 文件不存在时默认为 `abcd1234` |
| 本地 RTSP | `0.0.0.0:554/live0` | 输出编码固定为 H.264 |
| RTSP 输入传输 | TCP | FFmpeg `rtsp_transport=tcp`，打开超时 5 秒 |
| 模型 | `./data/model/yolov8.om` | 相对于程序启动目录 |
| 中文字库 | `./HZK16` | GB2312 16x16 点阵字库 |
| 4G 串口 | `/dev/ttyUSB0` | 115200、8N1、无流控 |
| 4G 状态文件 | `/tmp/4g_signal_strength` | `0..100` 表示有效百分比，`-1` 表示不可用 |
| 电量 | `6.5V` | 当前固定值，协议中以 `0.1V` 为单位发送 `65` |
| 4G 查询周期 | 30 秒 | 失败后每 5 秒重新打开串口 |
| 推理间隔 | 200 ms | 异步线程只保留最新待处理帧 |
| 拍照目录 | `/data/onvif_photos` | 创建失败时回退到 `./photos` |
| 升级文件目录 | `./received_files` | 首次收到合法 `F0H` 时创建，先写隐藏 `.part` 文件再原子发布 |
| 本地照片上限 | 100 张 | 按文件名排序删除最旧文件 |
| 内存照片队列 | 30 张 | 超出后释放最早照片 |
| 自动识别抓拍冷却 | 1 分钟无检测框 | 由 `AI_CAPTURE_COOLDOWN_NO_DETECTION_MS` 控制；检测框持续存在时只抓拍一次 |
| 音频告警文件 | `/opt/sample/svp/data/audio/alarm_audio.aac` 或 `.mp3` | 固定目录和文件基名，不读取环境变量；板卡只保留一个活动文件，启动时按唯一后缀选择格式 |
| 音频告警频率 | 20 分钟最多 10 次 | 检测到目标后异步播报；连续检测期间只触发一次，连续 60 秒无目标后允许再次触发 |
| 雷视视觉输入 | PPM(P6) | 自动抓拍先生成 `ai_capture_input.ppm`；仅在获取到实时雷达目标后接受 SDK 融合结果，并将 SDK 输出 PPM（包含线条/标记）转换回 JPEG 后按 84H/85H 上传 |
| 智能分析告警 | A7H/AAH | 自动识别抓拍启动 84H 图片上传后同步上报；兼容主站以 A7H 返回的 9 字节应答；未收到匹配应答时每 3 秒重发，最多 5 次，并在 JPEG 同目录保存 `.a7h` 告警数据域 |

### 音频告警播报

程序在 AI 检测到有效目标后异步触发音频告警，播放文件固定为以下两个路径之一：

```text
/opt/sample/svp/data/audio/alarm_audio.aac
/opt/sample/svp/data/audio/alarm_audio.mp3
```

音频文件支持 AAC（ADTS 帧）和 MP3（MPEG Layer III 帧）。程序启动时检查活动文件是否存在、非空且帧结构有效；如果 `.aac` 和 `.mp3` 同时存在则判定为歧义并关闭音频告警，不影响视频、抓拍和协议线程。音频播放通过对应的 MPP ADEC 解码并绑定 AO 输出，发送给 ADEC 的码流缓冲区使用 MMZ 内存并执行共享，避免出现 `mmb is not shared with pid` 错误。

告警次数按单调时钟统计，滚动窗口为 20 分钟，窗口内最多播放 10 次。连续检测到目标时不会重复触发；目标连续消失 60 秒后解除本次检测锁定。达到次数上限时丢弃新的播报请求，窗口中的旧记录过期后自动恢复。

音频支持通过 D4H 更新。下发文件名必须为 `alarm_audio.zip`，ZIP 根目录必须且只能包含以下两个同名异后缀文件之一：

```text
alarm_audio.zip
└── alarm_audio.aac       # 或 alarm_audio.mp3
```

文件完整下载并校验后，程序提取并验证对应格式的全部音频帧。安装前会将现有 `.aac`/`.mp3` 活动文件改名为 `.bak` 备份，再通过原子 `rename()` 安装新文件；新 ADEC/AO 链路重载成功后删除旧备份，失败则删除新文件并恢复旧文件。整个流程完成后板卡只保留一个活动音频文件。ZIP 条目缺失、同时包含两个后缀、格式校验失败或重载失败时返回 `FFFFH`；目标板需要提供 `unzip` 命令。

音量通过 `AudioAlarm::set_volume_db(int volume_db)` 调节，单位为 dB，支持 `-121` 到 `6` dB，默认值为 `0 dB`。AO 尚未启动时设置会在首次播报时自动应用，AO 已启动时立即生效；设置超出范围会被拒绝。

音频告警运行配置固定为 `/opt/sample/svp/alarm.conf`。文件缺失或为零字节时，程序自动补齐默认配置；已有非空配置不会被覆盖。默认生成由 `src/default_config.cpp` 统一处理，使用同目录唯一临时文件，完整写入并同步落盘后才原子替换，失败时清理临时文件并打印 `[default-config]` 错误日志。Web 配置页也提供受范围限制的编辑表单；保存采用同目录原子替换，运行中的程序在下次目标检测、目标消失判定或待播放告警处理时自动重新读取，无需重启。默认内容如下：

```text
# Audio alarm configuration
audio_enabled true
volume_db 0
alarm_window_minutes 20
alarm_max_count 10
target_clear_seconds 60
```

`audio_enabled` 控制本地报警是否播放；`volume_db` 同时控制本地报警和 A2H 语音广播的 AO 输出音量，范围为 `-121..6` dB。广播开始时会读取当前配置，配置热更新后在运行中的音频路径立即应用。`alarm_window_minutes` 和 `alarm_max_count` 定义滚动窗口与最多播放次数，范围分别为 `1..1440` 分钟和 `1..1000` 次；`target_clear_seconds` 是连续无目标后解除本次音频告警锁定的时间，范围为 `1..86400` 秒。配置中无效值会回退到对应默认值，未知配置项会被忽略，以保持后续扩展兼容。

## RTP 视频上送与卡顿优化说明

编码器目标帧率固定为 25 FPS。源流低于 25 FPS 或设备处理吞吐不足时，实际输出
帧率仍会低于目标值；`[video] fps` 是实际测量值。

本项目在收到主站 `89H` 视频传输指令后，会根据目标地址和 SSRC 将 MPP VENC 输出的 H.264 流封装为 RTP，并通过 `eth1` 上送到主站。当前实现同时支持 UDP 和 TCP 两种传输模式，默认由协议中的 `protocol` 字段决定：`0` 表示 UDP，`1` 表示 TCP。

### 典型卡顿现象与分析结论

在实际联调中，出现了以下特征：

- 初始阶段播放延迟较低，基本能保持较平稳的低时延输出；
- 运行一段时间后，主站播放会出现连续性卡顿、短时停顿或明显的回放拖影；
- 日志中经常出现 `TCP connect timeout`、`backpressure`、`send FU-A dropped`、`send RTP dropped` 等现象；
- 进一步分析后，问题不止是“单包没发出去”，而是“发送端在网络抖动、TCP 回压、超大 AU / 超大 NAL 分片场景下被拖住，导致后续帧被延迟或丢弃”。

### 已实施的优化

为缓解该问题，当前代码已从多个层面收敛 RTP 发送压力：

1. 发送路径由同步阻塞改为更稳健的发送方式。
   - 对 TCP 发送增加了非阻塞/短等待处理，避免一次短暂的 `EAGAIN`、`EWOULDBLOCK` 或 `ETIMEDOUT` 把主编码线程卡住。
   - 对 UDP 使用 `MSG_DONTWAIT`，避免因发送缓冲区满导致主流程被阻塞。

2. 引入了 RTP 发送队列与后台工作线程。
   - 编码线程将要发送的 AU 先入队，由后台线程异步处理，避免网络抖动时把视频编码和输出链路一起拖住。
   - `89H` 的目标地址、协议和 SSRC 在会话开始时一次性配置，编码线程不再逐帧争用网络发送锁。
   - `89H` 会话配置完成后，后台线程立即发起非阻塞 TCP 建链，不再等首个 IDR 入队；同一时刻只保留一个握手 socket，应用层 2 秒无进展即放弃，失败后按 0.3/0.6/1.2/2.4/4.8/9.6 秒退避（上限 10 秒），避免主站尚未释放旧会话时形成连接风暴；短于 10 秒即断开的连接不会立即清零退避级别。
   - 停止会话或连接异常时先执行双向 `shutdown` 再关闭 socket，使主站及时感知 EOF 并释放旧连接，避免第二次播放仍被前一会话占用。
   - TCP 建链完成前不入队任何帧；连接成功后主动请求新 IDR，避免无效 AU 和把启动、恢复时延绑在 GOP 周期上。
   - 应用层发送队列限制为 12 帧（25 fps 下约 480 ms），用于吸收 IDR 瞬时发送峰值；TCP 发送缓冲区沿用 1 MiB，避免瞬时峰值过早触发回压；队列满时仅等待 200 ms 给发送线程排空，持续拥塞才进入 IDR 恢复。
   - 队列溢出时保留已排队的完整 GOP，丢弃溢出后的新依赖帧；TCP 等待约 1 秒 GOP 的自然 IDR，UDP 才立即请求恢复 IDR；新 IDR 到来后替换旧队尾，避免回压时反复制造大 IDR 峰值。

3. 修正了 RTP 的帧边界标识。
   - 原来仅在关键帧上设置 Marker 位，现在改为在每个访问单元（AU）结束时设置 Marker 位，帮助接收端更准确地识别帧边界，减少缓冲重建和播放卡顿。

4. 调整了 RTP 时间戳节奏。
   - 以连接后的首个实际发送 AU 建立 90 kHz RTP 时钟基准，首包时间戳从 0 开始，后续按 AU 实际采集时刻计算；
   - 不再按固定或声明帧率累加，避免编码输出抖动、连接等待和队列清理后产生不符合真实时间的突发播放。
   - TCP 短暂断线后的重连保持原 SSRC 的 RTP 序列号和时间戳连续；仅新的 `89H` 会话从时间戳 0 开始，避免主站将重连后的首个 IDR 判为过期数据。

5. 降低了发送端的分片压力。
   - 将 RTP 单包负载上限从 1400 降为 1200，降低单包处理压力；
   - TCP 模式下按独立 RTP/RFC4571 包发送并保留当前包写入偏移；当前包零字节回压时可以放弃剩余 AU 而不破坏字节流，部分写入时则在同一包内继续发送；
   - 正常大 NAL 均按 RFC 6184 FU-A 完整分片，不再丢弃超过 64 个分片（约 75 KB）的运动画面；
   - 对超过 256 个分片（约 300 KiB）的异常 NAL 做保护性拒绝，避免单帧长时间占用链路；
   - UDP 发送缓冲区保持 256 KiB，发生拥塞时等待下一个自然 IDR，不把拥塞转化为持续增长的播放延迟。

6. 增加了码流连续性恢复。
   - 缓存编码器最新 SPS/PPS，并在 IDR AU 缺少参数集时自动补发，确保新建或重建的主站解码器具有完整参数；
   - 新会话和 TCP 建链成功时各执行一次 500 ms 限频的 IDR 请求，缩短等待时间且避免连续 IDR 码流峰值；
   - 发送失败或队列溢出后，在完整 IDR 到来前不发送依赖旧参考图像的 P 帧；
   - TCP 长度前缀或 RTP 包体已经部分写出时保留当前包偏移并最多续传 6 秒，仍无进展才关闭连接；尚未写出当前包任何字节时保留连接，不再仅因零字节回压主动重连；
   - 零字节回压期间暂停所有帧入队，后台每 100 ms 探测 socket；重新可写后等待约 1 秒 GOP 的自然 IDR，只有连接返回明确错误或部分包续传失败时才进入后台重连，避免接收窗口阻塞被放大为长时间重连卡顿。

7. 改善运动画面的编码质量。
   - H.264 由固定 1500 kbps CBR 改为分辨率自适应 AVBR，1080p 运动峰值限制为 2304 kbps，其他分辨率按像素数缩放并限制在 1024 到 2304 kbps；
   - 静止画面维持较低输出，画面运动剧烈导致复杂度上升时允许码率增长，减少运动区域的大块马赛克；
   - GOP 按实际帧率设置为约 1 秒，降低频繁 IDR 造成的瞬时发送峰值；新会话和 TCP 重连仍会主动请求 IDR。

### 关键日志说明

以下日志是当前判断链路状态的关键指标：

- `Protocol mode set`：说明视频会话参数已接收，目标地址、协议和 SSRC 将一次性装载到 RTP 传输层；
- `TCP connect timeout`：说明 TCP 连接在一段时间后出现抖动，需重点关注 `eth1` 路由、NAT、主站端口可达性和网络路径稳定性；
- `backpressure` / `dropped`：说明发送端已经出现缓冲满或短暂阻塞，应优先通过降低码率、减小包大小和减少分片来缓解；
- `len=...` 的值如果持续偏大，说明单个 AU 或 NAL 仍然偏大，需要继续压缩输出内容或降低编码压缩峰值。

### 进一步建议

如果后续仍观察到卡顿，建议按下面顺序继续排查：

1. 优先确认 `eth1` 到主站的网络路径是否稳定，是否存在中间设备 NAT、限速或端口过滤；
2. 观察是否仍存在极端大的 I 帧或高峰值 AU，必要时继续降低码率、降低帧率或进一步缩短 GOP；
3. 若 TCP 场景仍频繁超时，可优先切换到 UDP 兜底，或者在设备端对短暂网络抖动采用更强的丢包容忍策略；
4. 保留 RTP 相关日志，持续观察 `connect timeout` 与 `dropped` 的频率变化，作为判断优化成效的依据。

## 网页实时预览（HTTP-FLV / HLS）

板端把 VENC 输出的同一路 AU 额外分发两路**不转码**通道，本地 RTSP（`:554`）与主站 RTP 不受影响：

| 通道 | 地址 | 延迟 | 用途 |
|---|---|---|---|
| HTTP-FLV | `http://<板子IP>:8080/live.flv` | **0.5~1s** | 默认通道，内置 HTTP 服务，前端用 mpegts.js |
| HLS | `/hls/index.m3u8`（lighttpd 托管） | 2~3s | FLV 不可用时自动回退 |

### 程序侧

- 视频管线启动时同时开启 FLV 与 HLS，退出时自动关闭；
- FLV：独立线程监听 `0.0.0.0:8080`，每个客户端独立队列（上限 8MB，溢出后丢弃并等下一个 IDR）；新客户端从最近关键帧开始补发；
- HLS：分片写入 `/tmp/hls`，每片 1 秒、保留 3 片，m3u8 不带 `ENDLIST`；
- HLS 按需输出：页面播放 HLS 时每 10 秒上报一次心跳（`http://<板子IP>:8080/hls/heartbeat`），
  超过 30 秒没有心跳即停止封装并关闭 muxer；收到新心跳后等下一个关键帧恢复。
  无人观看时 HLS 不占 CPU、不写分片，也不产生网络流量；直接访问 `m3u8` 而不经面板的“实时预览”页
  （`/index.html` → `▶ 实时预览`）不会启动 HLS；
- 两者都要等第一个关键帧（含 SPS/PPS）才开始输出；
- 只对 H.264 输出 FLV，H.265 时前端自动回退 HLS。

日志确认：

```
[flv] HTTP-FLV listening on 0.0.0.0:8080/live.flv
[flv] AVC sequence header ready
[flv] client connected: 192.168.1.20
[hls] muxer started: /tmp/hls/index.m3u8 (codec=H.264)
```

### lighttpd（仅 HLS 需要）

把 [scripts/lighttpd_hls.conf](scripts/lighttpd_hls.conf) 的内容合并到 `/etc/lighttpd.conf`，核心是：

```conf
mimetype.assign = (
    ".m3u8" => "application/vnd.apple.mpegurl",
    ".ts"   => "video/mp2t"
)

$HTTP["url"] =~ "^/hls/" {
    alias.url = ( "/hls/" => "/tmp/hls/" )
}
```

校验并重启：`lighttpd -t -f /etc/lighttpd.conf && /etc/init.d/S50lighttpd restart`。

### 前端

```bash
cp scripts/index.html         /www/html/index.html
cp scripts/ptz.sh             /www/html/cgi-bin/ptz.sh   # 云台接口（校验 + 转发）
cp build/ptz_cli              /www/html/cgi-bin/ptz_cli  # 云台 socket 客户端（随程序编译）
cp <下载的 mpegts.min.js>     /www/html/mpegts.min.js   # FLV 播放（低延迟）
cp <下载的 hls.min.js>        /www/html/hls.min.js      # HLS 回退（可选）
chmod 0644 /www/html/index.html /www/html/mpegts.min.js /www/html/hls.min.js
chmod 0755 /www/html/cgi-bin/ptz.sh /www/html/cgi-bin/ptz_cli
```

两个播放库都不随仓库分发：

- `mpegts.js`（约 200KB）用于 FLV，缺省时自动改用 HLS；
- `hls.js 1.5.x`（约 500KB）用于 HLS 回退，Safari/iOS 用原生 HLS 可不需要。

访问 `http://<板子IP>/index.html`，点击顶部“▶ 实时预览”标签即可观看。播放器只在切到该标签页时按需加载脚本并拉流，切走立即停止（同时停发 HLS 心跳），右下角会显示当前使用的通道与缓冲时长。

预览页右侧是深色“云台控制”面板：八方向键（按住转动、松开停止）、变倍/聚焦/光圈（同一排图标键）、1~8 速度滑杆、灯光/雨刷开关，以及“预置点 / 巡航路径”两个列表（预置点调用/设置；巡航路径启动/停止/设置/删除，各 8 条）。面板与视频流解耦，不拉流也能操作。

所有动作统一 `POST /cgi-bin/ptz.sh`。脚本只做参数白名单校验，然后把一行 `action=...&dir=...&speed=...` 写进主程序的本机 Unix domain socket（默认 `/tmp/dxzh_qnq_ptz.sock`，权限 `0666`，不占网络端口），主程序 `PtzControl` 解析后交给执行器，并回写一行 `status=xxx&message=yyy`，脚本再转成网页需要的 JSON：

```text
浏览器 → ptz.sh（校验） → ptz_cli → /tmp/dxzh_qnq_ptz.sock → dxzh_qnq(PtzControl) → 执行器
```

板上 BusyBox 的 `nc` 多数版本不支持 `-U`（Unix domain socket），因此随程序一起编译了小客户端 `ptz_cli`；`ptz.sh` 依次尝试 `ptz_cli`（同目录 → `PATH`）、`nc -U`、`socat`。socket 文件不存在说明主程序未运行，连接失败说明残留了失效 socket，脚本会给出对应提示。

当前主程序侧只完成了通道与动作分发：未注册执行器时统一返回 `status=pending`，页面状态栏显示“接口未就绪”，实际云台转动/镜头/预置点/巡航/灯光雨刷动作待补充（在 `PtzControl::setCommandHandler()` 里接管即可，无需再改 CGI 和网页）。

### 注意事项

- FLV 走独立端口 **8080**，页面与板子需同网段且该端口可达；如需跨网段，请在防火墙上放行；
- FLV 延迟下限由编码 GOP 决定（当前 1s），采样到显示通常 0.5~1s；
- HLS 与主站共用同一路编码，网页卡顿不影响主站推流；
- 多客户端由 FLV 服务的独立队列支撑，队列溢出会丢帧并等下一个 IDR，不会拖慢编码主循环；
- H.265 编码下 Chrome 无法播放 FLV/HLS 的 HEVC，建议网页预览使用 H.264。

## 构建环境

### 依赖

- Hi3519DV500 SDK V2.0.2.0 MPP Sample。
- `aarch64-linux-gnu-gcc` 和 `aarch64-linux-gnu-g++` 交叉编译器。
- 项目 `3rdparty/` 中的 AArch64 FFmpeg、OpenSSL、zlib、gSOAP 和 RTSP 静态库。
- 项目 `3rdparty/nanoradar/` 中的 Nanoradar SDK 头文件及 AArch64 动态库。
- SDK 中的 MPP、ISP、SVP ACL、protobuf-c 等 HiSilicon 静态库。
- C++11、pthread 和 Linux socket/termios 接口。

自动识别抓拍默认生成 JPEG 上传文件和 PPM 雷视输入文件。每次融合前，程序通过 `sdk.getRadarTargets()` 从 SDK 的实时串口数据缓存读取原始雷达目标，再调用带 `RadarTarget` 列表的融合接口。雷视融合始终开启：

```bash
make clean
make -j4
```

雷达参数固定从 `/opt/sample/svp/SPC865_config.json` 加载，请在目标板上手动放置经现场标定的配置文件。配置中的 `virtualPort` 是板卡连接雷达的真实串口（例如 `/dev/ttyAMA4`），必须与 4G 采集串口 `/dev/ttyUSB0` 不同。程序会在首次需要融合时通过 `nanoradar_sdk_probe` 适配层启动雷达服务，并在退出时停止；SDK 单例、配置和融合调用均集中在该模块中。

板卡串口未支持 RS485 自动收发方向时，可启用 `nanoradar_sdk_probe` 内置的串口代理。代理让 SDK 使用伪终端，程序负责在写入真实串口前后控制收发方向。方向控制参数集中定义在 `src/nanoradar_sdk_probe.cpp` 文件顶部：

```cpp
#define NANORADAR_RS485_GPIO_ENABLE 1       // 已启用 RS485 收发方向控制
#define NANORADAR_RS485_GPIO_NUMBER (73)    // RS485_DE/RE 方向脚的 Linux GPIO 编号
#define NANORADAR_RS485_GPIO_ACTIVE_HIGH 0  // 1：高电平发送；0：低电平发送
#define NANORADAR_RS485_TURNAROUND_US 0     // 发送完成后保持发送态的微秒数
```

当前代理已按 GPIO73 启用。GPIO58、GPIO70、GPIO72 和 GPIO73 必须在自启脚本中完成导出并配置为输出；程序只写 `/sys/class/gpio/gpioN/value`，不会修改 GPIO 的导出和方向配置。GPIO77 不再由程序控制。进程需要具备写 GPIO 电平和读写串口的权限。代理固定使用 115200、8N1、无流控，并在 `tcdrain()` 确认发送完毕后切回接收态。若 GPIO 或串口初始化失败，本次融合会被禁用并记录明确错误，不会影响视频和协议线程。

报警灯使用 GPIO72，低电平打开，检测到 AI 目标时点亮，连续无检测框达到 1 分钟后关闭。GPIO70 为音频供电开关（低电平打开），完整控制函数已写入 `src/main.cpp`，但启动、报警、无目标和退出四个调用点当前均保留为注释；需要启用时取消对应 `set_audio_power(...)` 调用的注释即可，音频播放逻辑保持不变。

WiFi 供电由 GPIO58 控制，低电平供电、高电平断电。WiFi 自启脚本负责打开供电；程序关闭 WiFi 接口时先停止 `wpa_supplicant/udhcpc`，再关闭 `wlan0`。只有空闲超时关闭路径会等待 USB 传输和驱动解绑收敛后将 GPIO58 置 1，管理员手动关闭和进程退出保持模块供电，避免 USB WLAN 在仍被系统管理时断电。

启动期间最多重试3次；第一次启动 WiFi 前，程序会将已导出且已配置为输出的 GPIO58 拉高保持 1 秒、再拉低，以复位 WiFi 使能，然后执行启动脚本。接口已经 UP 时后续重试只等待 DHCP，避免重置 WiFi 服务导致启动阶段 disassoc。WiFi 启动失败时跳过本地 RTSP 服务，视频和其他业务线程仍继续；无 SSH/Web 连接达到空闲超时会停止本地 RTSP 并关闭 WiFi。接受主站视频请求也会停止本地 RTSP 服务，但不因此关闭 WiFi。

主站 `89H` 参数校验通过、准备启动 RTP 会话时，先关闭本地 RTSP 服务器和现有
预览连接，随后配置主站 TCP/UDP 传输。摄像机 RTSP 输入、解码、AI 和编码继续
运行。当前进程内不再重启本地 RTSP，即使主站发送 `8AH` 停止或网络异常，也
需重启程序才能再次启用本地预览。若开机阶段先收到 `89H`，会直接跳过本地
RTSP 启动。日志为 `[rtsp] local service disabled by master video request`。

程序启动后先等待 15 秒让系统驱动稳定，再启动 WiFi 监控。WiFi 获取 IPv4 成功，或连续 3 次启动尝试均失败后，程序才启动 Fibocom MC661-CN：等待 `/dev/ttyUSB0`、查询 `AT+GTUSBMODE?`，仅当前模式不是 74 时设置 `AT+GTUSBMODE=74`（ECM，必要时自动重启模块）、设置 `AT+CGDCONT=1,"IP","APN"`，再发送 `AT+GTRNDIS=1,1` 激活数据面。网卡名称按 `CELLULAR_IFACE`、`eth1`、`usb*`、`wwan*`、`enx*` 顺序自动选择，不再固定依赖 `eth1`。IPv4 配置优先重启对应接口的 `udhcpc` 获取地址；若系统没有可用 DHCP 或 DHCP 超时，则解析 `AT+GTRNDIS?` 返回的模块 IPv4 并自动配置。WiFi 和 4G 的生命周期分别由 `WifiManager`、`CellularManager` 单例管理。APN 可通过环境变量 `CELLULAR_APN` 覆盖，默认使用 `CHN-TELECOM`。4G ECM 启动完成后才启动 AT 信号采集，避免两者同时访问串口；已有 IPv4 时不会重复发送 AT 指令或启动 DHCP。

Makefile 的默认 SDK 路径是：

```text
/home/ebaina/Workspace/HongOUPI/Hi3519DV500_SDK_V2.0.2.0_MPP_Sample
```

不同环境应通过 `SDK_ROOT` 覆盖，不必修改 Makefile：

```bash
make clean
make -j4 SDK_ROOT=/path/to/Hi3519DV500_SDK_V2.0.2.0_MPP_Sample
```

默认构建（与上面的快速开始一致）：

```bash
make -j4
```

输出文件：

```text
build/dxzh_qnq
build/lib/libnanoradar_sdk.so
build/lib/libspc865_mergec.so
build/lib/libminizip.so.1
```

这些文件均为 AArch64 目标文件，不能直接在普通 x86_64 主机运行。构建时会从 `3rdparty/nanoradar/lib/` 自动复制 Nanoradar SDK 及其依赖到 `build/lib/`；`make clean` 会删除 `obj/` 和 `build/`。

## 目标机部署

模型和 HZK16 字库属于运行时资产，当前源码目录中没有包含 `data/model/yolov8.om` 和 `HZK16`，部署时必须从对应设备版本的资源包补齐。

建议保持以下运行目录结构，因为模型、字库和配置都按相对路径访问：

```text
onvif_demo/
├── dxzh_qnq
├── alarm.conf                 # 音频告警规则；首次启动自动生成
├── rtsp_auth.conf              # 首次启动时在当前工作目录自动生成
├── received_files/             # F0H-F3H 接收到的 BIN/OM 文件
├── HZK16
├── data/
│   └── model/
│       └── yolov8.om
├── lib/
│   ├── libavcodec.so.60
│   ├── libavformat.so.60
│   ├── libavutil.so.58
│   ├── libswresample.so.4
│   ├── libswscale.so.7
│   ├── libssl.so.1.1
│   ├── libcrypto.so.1.1
│   ├── libnanoradar_sdk.so
│   ├── libspc865_mergec.so
│   └── libminizip.so.1
└── device.conf                 # 首次启动后自动生成
```

可执行文件嵌入了相对运行路径 `$ORIGIN/lib`。将上述动态库放在可执行文件旁的 `lib/` 后可以直接启动；启动脚本也会将该目录加入 `LD_LIBRARY_PATH`：

```bash
cd /path/to/onvif_demo
./dxzh_qnq
```

运行用户需要具备以下权限：

- 访问 `/dev/ttyUSB0`。
- 绑定 UDP 端口 `20010`。
- 绑定 RTSP 特权端口 `554`，通常需要 root 或 `CAP_NET_BIND_SERVICE`。
- 创建 `/data/onvif_photos`，否则程序回退到当前目录的 `photos/`。
- 执行 `settimeofday()` 完成校时。
- 执行 `reboot()` 响应合法的 `08H` 重启命令。
- 使用 HiSilicon MPP、VB、VDEC、VPSS、VENC 和 SVP NPU 设备。

## 启动流程

程序当前忽略 `argc/argv`，不接受命令行参数。启动顺序如下：

1. 创建 Nanoradar SDK 单例，调用环境参数接口并回读校验；动态库或接口异常时立即退出。
2. 从当前工作目录加载 `./rtsp_auth.conf`；文件不存在时创建默认配置。
3. 使用配置中的账号密码初始化 `OnvifManager`，并用于 RTSP URL 认证。
4. 优先读取 `/tmp/onvif_device_context.cache`；缓存不存在时，从 `eth0` 执行 WS-Discovery。
5. 获取媒体 Profile 和 RTSP URL，失败时尝试海康路径 `/Streaming/Channels/101`。
6. 在 `iface_name:20010` 启动 UDP 接收和分发线程，确认回调全部注册后向初始主站发送 `00H` 开机联络包；收到合法帧后切换到实际来源地址。
7. WiFi 成功后启动本地 RTSP 服务 `0.0.0.0:554/live0`；WiFi 启动失败时跳过本地 RTSP，其他处理继续。
8. 初始化照片目录、HZK16 字库和 `/dev/ttyUSB0` 信号采集线程。
9. 拉取摄像机 RTSP，初始化 MPP VDEC/VPSS/VENC 和 YOLOv8。
10. 检测框绘制完成后自动抓拍：先生成 PPM 作为雷视 SDK 视觉输入；只有获取到实时雷达目标且融合成功时，才将 SDK 输出 PPM（包括 SDK 线条/标记）转换回当前帧，再编码 JPEG 并上传；后续视频帧显示最近一次成功融合结果。
11. 循环执行解码、异步推理、叠加绘制、手动/周期拍照、H.264 编码及输出。
12. 收到 `SIGINT`、`SIGTERM` 后停止线程并释放资源。

首次成功发现后会生成：

```text
/tmp/onvif_device_context.cache
```

摄像机地址、Profile 或密码变化后，应删除该临时缓存再启动程序，以触发重新发现。

## RTSP 认证配置

程序从当前工作目录读取 `./rtsp_auth.conf`，与 `./device.conf`、`./HZK16` 和 `./data/model/yolov8.om` 的路径规则一致。文件不存在时以 `0600` 权限创建：

```text
user=admin
pass=abcd1234
```

修改配置后重新启动程序即可生效。`user` 和 `pass` 都必须存在且不能为空，单项最长 63 字节；配置无效时程序会报错退出。为确保配置始终生效，程序会替换 ONVIF 返回的 RTSP URL 中已有的认证字段，而不仅是在 URL 缺少账号时添加。

必须从部署目录启动程序：

```bash
cd /path/to/onvif_demo
./dxzh_qnq
```

使用 systemd 时应设置 `WorkingDirectory=/path/to/onvif_demo`，否则 `./` 会指向服务管理器提供的其他工作目录。

该配置同时用于 ONVIF SOAP 请求和 RTSP 拉流。文件包含明文密码，应保持仅设备运行用户可读写；自动创建时权限为 `0600`。

## 环境变量

| 变量 | 作用 | 说明 |
| --- | --- | --- |
| `ONVIF_YOLOV8_DUMP_H264` | 将 VENC 输出写入指定 H.264 文件 | 以 `wb` 方式打开，会覆盖同名文件并持续占用存储空间 |
| `ONVIF_YOLOV8_TRACE_TXT` | 输出 VENC 跟踪日志到指定文件 | 用于分析 VB、送帧和取流状态 |
| `ONVIF_RELAY_DECODE_ONLY=1` | 主程序跳过本地 RTSP 服务 | 当前内部推流函数仍将 `decode_only` 固定为 0，模式尚未完整贯通，不建议生产使用 |

示例：

```bash
ONVIF_YOLOV8_TRACE_TXT=/tmp/venc_trace.txt \
ONVIF_YOLOV8_DUMP_H264=/tmp/output.h264 \
./dxzh_qnq
```

## 进程退出

程序不读取标准输入，也不创建键盘监听线程。通过 `SIGTERM` 或 `SIGINT` 停止进程，程序会执行网络、串口、协议和视频资源清理。

## 自定义 UDP 协议

### 通用帧格式

所有多字节整数按高字节在前排列：

| 偏移 | 长度 | 字段 |
| --- | ---: | --- |
| 0 | 1 | 起始码，固定 `68H` |
| 1 | 6 | 设备编号 |
| 7 | 1 | 控制字 |
| 8 | 2 | 数据域长度，大端序 |
| 10 | N | 数据域 |
| 10+N | 1 | 校验码 |
| 11+N | 1 | 结束码，固定 `16H` |

总帧长必须为 `12 + N`。例如数据域长度为 8 时，完整帧必须是 20 字节，而不是 16 字节。

校验码计算范围为“设备编号、控制字、数据域长度和数据域”，不包含起始码、校验码和结束码：

```text
checksum = ~(sum(bytes[1 .. 9+N]) & 0xFF)
```

接收端会依次校验起始码、总长度、结束码、6 字节设备编号和校验码，任一不匹配都会丢弃整帧。

### 已注册控制字

| 控制字 | 功能 | 主要数据域 | 当前行为 |
| --- | --- | --- | --- |
| `00H` | 开机联络 | 协议版本 2 字节 | 版本固定 `0300H`；未确认时每 60 秒重发 |
| `01H` | 校时 | 请求为 0 字节；响应为年月日时分秒 6 字节 | 响应延迟不得超过 20 秒；需要系统校时权限 |
| `02H` | 设置密码 | 原密码 4 字节 + 新密码 4 字节 | 成功后写入 `device.conf`；失败返回 `FFFFH` |
| `03H` | 参数配置 | 密码及配置共 18 字节 | 更新心跳、采集、休眠、在线、重启时间和加密串 |
| `05H` | 心跳 | 时间 6 字节 + 信号 1 字节 + 电压 1 字节 | 默认按配置每分钟发送，不被其他命令推迟 |
| `08H` | 装置重启 | 密码 4 字节 | 校验通过并成功应答后调用系统重启 |
| `82H` | 拍照时间表 | 密码 4 + 通道 1 + 组数 1 + 每组 3 字节 | 保存通道、时、分和预置位配置 |
| `83H` | 主站请求拍照 | 通道 1 + 预置位 1 | 原样应答；完成预置位和拍照后发送 `84H`，收到原样应答才发送 `85H` 数据 |
| `84H` | 终端请求上传照片 | 时间 6 + 通道 1 + 预置位 1 + 总包数 2 | 周期上传前发送；主站需原样应答 |
| `85H` | 图像数据 | 通道 1 + 预置位 1 + 包号 2 + JPEG 数据 | 每包 JPEG 载荷最大 1024 字节 |
| `86H` | 图像结束 | 通道 1 + 预置位 1 | 全部数据发送后延迟 2 秒发送 |
| `87H` | 补包请求 | 通道 1 + 预置位 1 + 补包数 1 + 包号列表 | 补包数为 0 表示主站已完整接收 |
| `89H` | 开始视频上送 | 通道、码流、协议、IP、端口、SSRC，共 13 字节 | 建立 RTP UDP/TCP 输出目标 |
| `8AH` | 停止视频上送 | 通道 1 + 码流 1 + SSRC 4 | 校验会话后关闭 RTP socket 并返回结果 |
| `D4H` | HTTP(S) 文件下发 | 密码 4 + 文件名 64 + 大小 4 + 校验方式 1 + 校验值 64 + HTTP/HTTPS URL | 原样应答后异步下载、校验并发布到 `received_files` |
| `F0H` | 文件传输开始 | 密码 4 + 类型 1 + 大小 4 + 文件名最多 50 | 同时兼容固定 50 字节字段和省略尾部填充的实际长度文件名；当前接受类型 3 和安全的普通文件名 |
| `F1H` | 文件数据 | 包号 4 + 最多 1024 字节数据 | 自动识别包号大端/小端编码，支持乱序、重复包和不足 1024 字节的末包 |
| `F2H` | 文件传输结束 | 请求无数据；响应状态码 2 | 完整落盘后返回 `0000H`，否则返回错误并按需请求补包 |
| `F3H` | 文件补包请求 | 数量 1 + 每个包号 2 | 终端发送，每帧最多携带 6 个缺包号 |

### `89H` 视频目标数据域

| 字段 | 长度 | 说明 |
| --- | ---: | --- |
| 通道号 | 1 | 当前接受 1 或 2 |
| 码流类型 | 1 | 当前接受 0、1 或 2；不会改变摄像机输入 Profile |
| 传输协议 | 1 | 0 为 UDP，1 为 TCP |
| 目标 IPv4 | 4 | 网络字节序 |
| 目标端口 | 2 | 网络字节序 |
| SSRC | 4 | RTP SSRC，大端序 |

VENC 输出按 Annex-B 起始码拆分 H.264 NAL，RTP Payload Type 固定为 96，RTP 包上限为 1200 字节。大 NAL 使用 RFC 6184 FU-A 分片；TCP 模式在每个 RTP 包前增加 RFC 4571 的 2 字节长度字段。TCP 建链超时为 2 秒，发送线程每 200 ms 检查一次可写状态，发送缓冲区请求值沿用 1 MiB。当前 RFC4571 包零字节回压时保留连接并暂停帧入队，后台每 100 ms 探测 socket，恢复可写后等待自然 IDR；包已经部分写出时保留偏移并最多续传 6 秒，避免丢失包边界。建链完成前不积压 P 帧，连接成功后主动请求新 IDR，并确保 IDR 前带有缓存的 SPS/PPS。RTP 时间戳以首次建链成功时刻为基准，并按 AU 实际采集时刻推进。

## 文件接收与升级接口

### `D4H` HTTP(S) 文件下发

`D4H` 只接受合法的 HTTP 或 HTTPS URL，HTTP/HTTPS 之间的重定向也受支持。URL 字段可直接以最后一个字符结束，也可包含尾部 NUL/空格填充。服务端生成的 URL 如果使用 `localhost`、`localhost.`、`127.0.0.0/8` 或 IPv6 回环地址，设备会保留端口、路径和查询参数，仅将主机替换为该 D4H UDP 报文的来源 IPv4；例如来自 `121.15.194.102` 的 `http://localhost:10048/upload/a.zst` 会解析为 `http://121.15.194.102:10048/upload/a.zst`。非回环主机保持原值。文件名允许字母、数字、点、下划线、连字符和半角括号，仍禁止路径分隔符及 `..`。

D4H 数据域按以下顺序排列，偏移量从数据域第一个字节（密码）开始计算；整数使用大端字节序：

| 偏移 | 长度 | 字段 | 说明 |
| ---: | ---: | --- | --- |
| `0` | 4 | 密码 | 与设备当前密码逐字节比较 |
| `4` | 64 | 文件名 | 尾部 NUL/空格会裁剪；只允许字母、数字、`.`, `_`, `-`, `(`、`)` |
| `68` | 4 | 文件大小 | `1..64 MiB`；下载响应不能超过该值 |
| `72` | 1 | 校验方式 | `0` 为 MD5，`1` 为 SHA-256 |
| `73` | 64 | 校验值 | MD5 使用前 16 字节，SHA-256 使用前 32 字节，其余字节为填充 |
| `137` | 变长 | HTTP/HTTPS URL | 只允许 ASCII 可打印字符和 `http`/`https` scheme |

最短数据域长度为 `138` 字节。URL 不设独立的固定上限，但整个 UDP 协议帧仍受 `UdpComm` 的最大帧长度限制。

设备在 URL 合规校验前打印报文中的完整原始 URL 字段及字节长度，控制字符和非 ASCII 字节以 `\\xNN` 形式转义，因此 URL 无效时仍能看到服务端的实际下发内容。随后依次打印解析后的原始 URL、替换后的有效 URL、HTTP 重定向后的最终 URL、响应码和接收字节数。校验方式 `0` 使用 MD5 的前 16 字节，方式 `1` 使用 SHA-256 的前 32 字节，64 字节校验字段的剩余内容作为填充忽略。只有 HTTP 200、文件大小和摘要全部匹配后，临时文件才会发布到 `./received_files`。

首次执行 D4H 下载时会打印 libcurl 版本、SSL 能力、HTTPS 协议和实际 TLS 后端，例如 `[curl] version=7.88.1, SSL=yes, HTTPS=yes, backend=OpenSSL/1.1.1w`。任一能力缺失都会停止下载并打印明确错误。当前版本为兼容现场自签名证书，libcurl 配置为关闭 HTTPS 证书链和主机名校验（`CURLOPT_SSL_VERIFYPEER=0`、`CURLOPT_SSL_VERIFYHOST=0`）；`https_ca_file` 会传给 libcurl 并记录日志，但在这两个校验开关保持关闭时不能提供服务端身份认证。需要校验服务端身份时，应使用受信任网络并同步修改校验开关和 CA 部署配置。

D4H 的处理顺序如下：

```text
UDP 收包/协议帧校验
  -> D4H 固定字段解析
  -> 密码、文件名、大小、摘要方式和 URL 校验
  -> 解析 URL；必要时把回环主机替换为 UDP 来源 IPv4
  -> 原样回 D4H 应答（表示已接受并排队）
  -> detached 线程创建 ./received_files/.<name>.http.part.*
  -> libcurl 下载（只允许 HTTP/HTTPS，最多 5 次重定向）
  -> HTTP 200、长度、摘要、fsync 全部通过
  -> rename 临时文件为 ./received_files/<name>
  -> 调用 FileReceivedHandler/FileProcessor
```

D4H 应答发生在后台下载开始前，拒绝的报文不会应答；应答也不代表文件已经下载或安装成功。D4H 没有 F2H 那样的最终状态应答，最终结果通过 `[D4H] download finished` 日志和 `FileProcessor` 处理结果观察。下载连接超时为 15 秒，单次下载总超时为 5 分钟；响应体在 libcurl 回调中超过声明大小会立即终止。下载失败、大小或摘要不匹配、`fsync` 失败、原子发布失败时，隐藏临时文件会被删除，正式文件不会被发布。

相同文件名的并发 D4H 任务没有队列锁，主站应等待上一任务的完成日志后再下发同名文件。成功发布时使用同一目录内的 `rename()`，因此已存在的同名文件可能被原子替换；升级包和音频包的后续动作由 `FileProcessor` 决定。

文件接收由 `MessageHandler` 内部状态机处理。`F0H` 校验 4 字节装置密码、文件类型、大小和名称；当前只接受类型 `3`，文件名可由字母、数字、点、下划线和连字符组成，不允许路径分隔符或 `..`。文件大小必须为 `1..64 MiB`，该上限保证每个 1024 字节包都能使用 `F3H` 的 2 字节包号请求补传。

收到合法包头后，程序在 `./received_files` 中创建 `.<文件名>.part`，使用 F1H 的 4 字节大端包号定位写入，因此可以接收乱序包并安全覆盖重复包。收到 `F2H` 后：

- `BBBBH` 为协议保留的“正在校验数据包”状态；当前校验同步完成，不产生该中间状态。帧校验失败的 F1H 会被 UDP 层丢弃并作为缺包处理。
- 存在缺包时返回 `EEEEH`，随后每次只发送一个最多包含 6 个包号的 `F3H`；主站重复发送 F2H 后继续请求下一批，避免一次性发送大量补包请求淹没 UDP 队列。F3H 的 2 字节包号固定按协议使用大端序，F1H 的兼容小端行为不影响 F3H。
- 5 分钟没有收到文件协议数据，或结束命令到达时没有活动任务，返回 `FFFFH`。
- 全部数据到齐后执行 `fsync()`，再通过 `rename()` 原子发布正式文件，最后返回 `0000H`。

完整文件发布后通过 `MessageHandler::setFileReceivedHandler()` 调用 `FileProcessor`。精确文件名 `dxzh_qnq.zip` 和 `yolov8.zip` 会在 `./.update` 中原子生成升级请求，由独立 supervisor 执行；精确文件名 `alarm_audio.zip` 会提取根目录中唯一的 `alarm_audio.aac` 或 `alarm_audio.mp3`，校验对应格式后备份旧音频、原子替换并立即重载；其他 `.bin`、`.om` 或普通文件继续只暂存。处理结果的 2 字节状态码会作为 `F2H` 最终响应发送。

### 原子升级与守护进程

部署 [scripts/dxzh_qnq_supervisor.sh](scripts/dxzh_qnq_supervisor.sh) 到 `/opt/sample/svp/dxzh_qnq_supervisor.sh`，部署 [scripts/S99dxzh_qnq](scripts/S99dxzh_qnq) 到 `/etc/init.d/S99dxzh_qnq`，并用 [scripts/service.sh](scripts/service.sh) 完整替换 `/www/html/cgi-bin/service.sh`，三者均设为 `0755`。设备需要提供 `unzip`、`od`、`dd`、`awk`、`sync`、`readlink` 与 `reboot`；ZIP 条目检查优先使用 `unzip -Z1`，BusyBox 不支持该选项时自动回退到 `unzip -l`。

升级包格式严格为：

- `dxzh_qnq.zip` 根目录只需包含文件 `dxzh_qnq`；supervisor 校验非空 AArch64 ELF 后，在 `/opt/sample/svp` 同目录生成临时文件。
- `yolov8.zip` 根目录只需包含文件 `yolov8.om`；supervisor 校验非空后，在 `/opt/sample/svp/data/model` 同目录生成临时文件。

supervisor 使用 PID 文件和 `/proc/<pid>/exe` 精确管理程序，不使用可能匹配到守护脚本自身的 `pgrep -f`。supervisor 始终常驻，`S99dxzh_qnq` 通过 `/tmp/onvif_control` 命令文件向它提交启动、停止和重启请求，避免 CGI 用户没有权限直接向 root 进程发信号。停止时先向所有同路径实例发送 `SIGTERM`，最多等待 30 秒完成 RTSP、VDEC、VPSS、VENC 和 SYS/VB 清理；仅超时后才使用 `SIGKILL`，随后额外等待 3 秒再启动。Web CGI 只控制 `S99dxzh_qnq`，不再直接杀死或 `nohup` 启动 `dxzh_qnq`，因此不会与 supervisor 的自动拉起产生双实例竞争。

控制结果以实际进程为准：停止必须确认 `/proc` 中已不存在 `dxzh_qnq`，重启必须确认旧 PID 消失且出现不同的新 PID。进程文件被原子替换后，`/proc/<pid>/exe` 会显示 `dxzh_qnq (deleted)`，脚本仍会将该旧映像识别为必须停止的真实进程。信号发送失败、旧进程无法结束或新进程未启动都会返回错误，Web 不再仅根据 PID 文件消失就报告成功。日志统一保存在 `/opt/sample/svp/log`，程序运行日志最多保留 1000 行，supervisor、Web 控制及升级失败日志最多保留 50 行。

Web 重启采用异步请求：CGI 成功发布请求后立即返回，不同步等待最长 30 秒的优雅退出、3 秒 MPP 释放等待和新程序初始化，因此不会触发 Web 服务器 CGI 超时。supervisor 在 `/var/run/dxzh_qnq.state` 中依次维护 `restarting` 和最终的 `running` 或 `error` 状态；页面可轮询 `status`/`list`，只有状态回到 `running` 且 PID 已变化时才表示重启真正完成。

升级时先完成 ZIP 校验，再停止当前程序，将当前目标保存为同目录 `.rollback`，最后通过同文件系统 `mv` 原子替换。新程序必须打印构建标记并稳定运行 30 秒；新模型必须打印 `ACL inference enabled` 并继续稳定运行 15 秒。验证失败会原子恢复 `.rollback` 并重新启动旧版本；验证成功则删除请求和压缩包并执行 `reboot`。日志位于 `/opt/sample/svp/log`。

部署命令示例：

```bash
cp scripts/dxzh_qnq_supervisor.sh /opt/sample/svp/dxzh_qnq_supervisor.sh
cp scripts/S99dxzh_qnq /etc/init.d/S99dxzh_qnq
cp scripts/service.sh /www/html/cgi-bin/service.sh
chmod 0755 /opt/sample/svp/dxzh_qnq_supervisor.sh /etc/init.d/S99dxzh_qnq /www/html/cgi-bin/service.sh
sync
reboot
```

新版 `S99dxzh_qnq` 使用 ready 文件区分旧 supervisor 与当前 supervisor。首次控制时如果发现旧版 supervisor，会先等待旧 supervisor 退出，再启动新 supervisor 并接管或停止现有 `dxzh_qnq`。部署后仍建议重启设备一次，以清理更早期未保存 PID 的后台 watchdog 循环。

目标板启动脚本固定通过 `/bin/sh /opt/sample/svp/dxzh_qnq_supervisor.sh` 启动 supervisor，不依赖脚本直接执行时的解释器行为。supervisor 不再安装命令控制用的 `HUP/USR1/USR2` trap，所有控制均通过命令目录完成；这避免了部分 BusyBox `ash` 在安装信号 trap 前退出而无法生成 ready 文件。启动失败时 `S99dxzh_qnq` 会直接输出 PID、ready 文件值和 `/opt/sample/svp/log/onvif_watchdog.log` 最后五行。程序异常退出后会按 30、60 秒间隔重试；连续三次异常退出后停止自动重启，稳定运行 60 秒后重置失败计数。

`process.sh` 只读进程列表，不参与生命周期管理，可以保留。首次部署时 supervisor 需要由 root 启动（建议随系统启动）；之后 `service.sh` 只需对 `/tmp/onvif_control` 具有创建文件权限，不需要直接向 `dxzh_qnq` 或 supervisor 发信号。

## 拍照与上传状态机

拍照使用 FFmpeg MJPEG 编码器将当前叠加后的帧转换为 JPEG。上传状态如下：

```text
空闲
  | 周期拍照
  v
等待 84H 应答 --3 秒重试，最多 5 次--> 放弃
  | 应答数据完全一致
  v
逐包发送 85H
  |
  v
等待 2 秒 -> 发送 86H
  |
  v
等待 87H --补包--> 再次发送 86H
  |
  +--补包数为 0--> 完成
  +--30 秒无确认--> 重发 86H，最多 5 次后放弃
```

主站通过 `83H` 主动拍照时，终端先原样返回 `83H`。预置位为 0 时拍摄当前位置；非 0 时先调用 ONVIF 转到对应预置位，成功后等待 1 秒再拍摄。若预置位调用失败，记录错误并回退为拍摄当前位置。照片生成后终端发送 `84H`，只有收到主站对 10 字节数据域的原样应答后才进入 `85H` 分包发送；未收到应答时每 3 秒重发一次 `84H`，最多发送 5 次。程序还会每 20 分钟触发一次终端主动拍照上传。

## 4G 信号与水印

`MessageHandler` 内部线程独立管理 4G 串口，不阻塞视频主循环：

1. 以 115200 8N1 打开 `/dev/ttyUSB0`。
2. 首次成功打开串口时查询一次 SIM ICCID，优先发送 `AT+CCID\r`，失败后兼容尝试 `AT+ICCID\r`。
3. ICCID 查询结果打印为 `[4G] SIM ICCID: <卡号>`；一轮查询失败后本次程序运行不再重试。
4. 每 30 秒发送一次 `AT+CSQ\r`。
5. 解析 `+CSQ: <rssi>,<ber>`，接受 `0..31`，`99` 表示未知。
6. 使用 `(rssi * 100 + 15) / 31` 转换为 `0..100%`。
7. 串口或查询失败时关闭并在 5 秒后重试。
8. 信号值同时用于 `05H` 心跳和视频水印。
9. 将信号百分比原子写入 `/tmp/4g_signal_strength`，供其他进程或功能读取。

状态文件只包含一行十进制整数：

```text
78
```

取值 `0..100` 表示有效信号百分比；`-1` 表示监测线程尚未取得有效值、串口/AT 查询失败或监测线程已停止。写入过程先生成同目录临时文件，再通过 `rename()` 原子替换正式文件，读取方不会看到半写内容。例如：

```bash
signal_strength=$(cat /tmp/4g_signal_strength)
```

水印通过 HZK16 GB2312 字模和内置 ASCII 5x7 字模直接写入 YUV420/NV12/NV21。`yolov8_draw_text()` 提供 `chinese_scale` 和 `ascii_scale` 两个参数，可分别调整中文与数字/英文大小。当前设备水印调用值为中文 2 倍、ASCII 4 倍。

缺少 `HZK16` 时数字仍可显示，但中文标签和中文设备状态会缺失。信号不可用时显示“信号:无”，电量当前始终显示固定的 `6.5V`。

## 配置文件

程序在启动目录读取 `./device.conf`。文件不存在时自动创建默认配置：

```text
# Device Configuration
password 1234
heartbeat_interval 1
collect_interval 20
sleep_duration 0
online_duration 5
restart_day 0
restart_hour 0
restart_minute 0
cipher 1234
https_ca_file -
photo_channel 1
photo_group_count 0
```

其中 `heartbeat_interval` 单位为分钟。`https_ca_file` 为 D4H HTTPS 下载传给 libcurl 的 CA PEM 路径，`-` 表示使用 OpenSSL 默认路径；当前 D4H 为兼容现场自签名证书关闭证书链和主机名校验，因此该配置不会单独启用服务端身份认证。控制字 `02H`、`03H` 和 `82H` 会更新该文件。配置文件包含控制密码，部署时应限制文件权限。

Web 管理页面的“音频告警”配置区域对应 `/opt/sample/svp/alarm.conf`。部署网页脚本时需同时更新 `scripts/index.html` 与 `scripts/config.sh`，后者只允许读写受限的配置文件列表并对 `alarm.conf` 使用原子写入。

## YOLOv8 模型约束

- 模型路径固定为 `./data/model/yolov8.om`。
- 模型索引固定为 0，batch 固定为 1。
- 后处理输出节点名必须为 `output0` 和 `output0_`。
- NMS 阈值为 `0.9`，置信度阈值为 `0.15`。
- 当前类别仅 1 类：鸟（class_id = 0）。
- 推理初始化失败时会记录日志并禁用检测，但视频链路仍尝试继续运行。
- 输入帧按模型输入分辨率复制/缩放，异步工作线程会用新提交帧替换尚未处理的旧帧，以控制延迟。

更换模型时必须同步确认输出节点、输出布局、类别数量和类别顺序，不能只替换 `.om` 文件。

## 常见故障

`udp_online.conf` 示例：

```ini
target_ip=115.175.224.139
target_port=20010
iface_name=eth1
device_id=DXCSQ1
```

### `Cannot open RTSP input`

- 检查摄像机地址、账号、密码和 RTSP 服务。
- 删除 `/tmp/onvif_device_context.cache` 后重新发现。
- 确认 `eth0` 与摄像机在可达网络中。
- 使用摄像机工具验证输入 URL 是否能通过 TCP 拉流。

### `eth1 not found, UDP disabled`

程序不会启动主站控制 UDP。确认 `udp_online.conf` 的 `iface_name` 是系统实际网卡名；程序不会自动选择其他网卡。

### 水印没有显示

- 确认程序从包含 `HZK16` 的目录启动。
- 确认编码调用仍为 `yolov8_encode_and_push_frame(dec_frame)`。
- 不要直接改回 `yolov8_encode_and_push_mpp_frame()`，否则 CPU 绘制结果可能不进入 VENC。
- 检查输出播放器是否连接本地 `rtsp://<设备IP>:554/live0`，而不是摄像机原始 RTSP。

### 4G 显示“无”

- 检查 `/dev/ttyUSB0` 是否存在及权限。
- 使用串口工具确认模块接受 115200 8N1 和 `AT+CSQ`。
- 确认该串口没有被其他进程占用。
- 查看 `[4G]` 日志；`CSQ=99` 表示信号未知。

### `84H no ack after 5 attempts`

终端主动上传要求主站将收到的 10 字节 `84H` 数据域原样返回。通道、预置位、时间或总包数任一不一致都会被忽略。

### `TCP send FU-A failed: Resource temporarily unavailable`

该错误表示主站没有持续读取 TCP RTP 数据，导致设备发送缓冲区耗尽。当前 RFC4571 包尚未写入时，程序会保留连接、清空依赖帧并暂停继续入队，socket 恢复可写后等待自然 IDR；当前包已经部分写入时会保留偏移继续发送，续传 6 秒仍失败才关闭连接。主站侧应确认：

- TCP 建链后持续读取数据，不能只建立连接而不消费 socket。
- 按“2 字节大端 RTP 长度 + RTP 包”解析 RFC 4571 数据。
- 接收和解码线程之间有足够大的队列，关键帧到达时不会阻塞网络读取线程。
- 网络可用带宽高于 H.264 输出码率。

## 当前限制与后续改进

- 模型路径和 4G 串口仍是硬编码，建议迁移到统一配置文件或启动参数。
- `ONVIF_RELAY_DECODE_ONLY` 只影响 `main()` 的 RTSP 服务启动，`VideoPipeline` 当前仍固定执行完整处理链路。
- `82H` 拍照时间表能够接收并保存，但当前周期任务仍按固定 20 分钟触发，没有按时间表调度。
- `device.conf` 的 `photo_group` 保存格式包含多个字段，而当前加载解析只读取键后的第一个 token，重启后时间表恢复逻辑需要完善。
- 部分扩展摄像机动作目前只是占位成功返回，电源、光圈和聚焦动作也未实际实现。
- `89H` 中的码流类型当前仅保存，不会切换 ONVIF Profile 或输入主/子码流。
- RTP 时间戳按 AU 的单调时钟采集时刻计算，以首次建链成功为基准，不依赖源流声明帧率。
- UDP 回调表和部分全局状态依赖当前初始化/销毁顺序；扩展多线程写入时需要补充同步保护。
- 当前日志包含协议原始包、目标地址和大量 RTP 调试信息，生产环境建议增加日志等级和敏感字段脱敏。
- 摄像机密码、控制密码及主站地址存在源码或明文配置中，生产部署应使用安全配置和最小权限。

## 语音广播（A2H / A3H）

当前支持一个音频输出通道（通道号 `1`），使用 SDK G.711 A-law / μ-law
解码器和 ADEC → AO 播放链路。广播占用音频输出期间暂停本地告警触发；
本地告警正在播放或等待播放时，广播请求返回忙（错误码 `1`）。广播不依赖
本地告警 AAC/MP3 文件是否存在，也不受 `audio_enabled` 开关影响；广播和本地报警
共用 `alarm.conf` 中的 `volume_db` AO 音量设置。GPIO70 在广播期间保持供电，结束后恢复本地告警要求的供电状态。

`A2H` 数据域固定为 27 字节：

| 偏移 | 字节数 | 含义 |
| --- | --- | --- |
| 0 | 1 | 通道号，当前为 1 |
| 1 | 1 | 编码：0=G711A，1=G711u |
| 2 | 1 | 采样率索引：0~7 对应 8000、11025、16000、22050、24000、32000、44100、48000 Hz |
| 3 | 1 | 位宽：0=8 位，1=16 位；G.711 压缩负载由 SDK 解码为 16 位 PCM 输出 |
| 4 | 1 | 传输协议：0=UDP，1=TCP |
| 5 | 16 | 发送端 IPv4 文本，尾部 NUL 或空格填充 |
| 21 | 2 | 发送端端口，大端 |
| 23 | 4 | SSRC，大端 |

接受后原数据域回显 `A2H`，再启动接收线程。失败应答为
`通道(1) + 错误码(2，大端) + SSRC(4，大端)`：1=音频忙，3=参数或音频设备
初始化失败，4=建链、握手、接收或播放失败。目前未定义低电量禁播阈值，
因此未主动产生错误码 2。SDK 不支持的采样率组合在初始化失败时返回 3，
各采样率的实际播放效果需在目标板验证。

- UDP：终端向发送端发出 `通道(1) + 终端号(6) + SEQ(1)`；首先发送 SEQ=0，
  收到相同数据的回包后发送 SEQ=1，然后接收 RTP。SEQ=0 每秒重试，最多 5 次。
- TCP：终端主动连接，5 秒连接超时；连接后先发送 `通道(1) + 终端号(6)`。
  随后按与视频链路一致的 RFC 4571 格式接收：`RTP长度(2，大端) + RTP包`，
  支持 TCP 拆包和粘包，也接受 `$ + 通道 + 2字节大端长度 + RTP` 的 interleaved 封装。
  图示未指定 TCP 分包方式，此处采用该项目约定。
- IP 的 16 字节字段按上述 IPv4 文本约定解析；图示未指定 IP 字段编码。
- RTP 校验版本、SSRC 和负载类型（PCMA=8、PCMU=0，或动态类型 96~127），
  处理 CSRC、扩展头和 padding，丢弃重复/迟到包；当前没有乱序重排缓冲。
  UDP 严格匹配 A2H 中的 SSRC。TCP 对已连接的独立媒体 socket，锁定首个完整且
  编码类型有效的 RTP 包的媒体 SSRC，兼容服务器媒体 SSRC 与命令会话标识不同
  的情况；锁定后禁止中途切换 SSRC。A3H 仍匹配原始 A2H 会话标识，不能改用
  该媒体 SSRC。锁定日志同时打印 `locked` 和 `request`。
  等待下一帧时允许长时间静音，直到 A3H 或对端断线；TCP 帧接收中途无进展
  10 秒才视为残帧超时并上报 A2H 错误 4。
- RTP 中的裸 G.711 负载不能直接作为本 SDK 的 ADEC 输入。广播侧跨包缓存
  不足 160 字节的样本，每 160 字节加 `00 01 50 00` SDK 私有帧头，以
  `OT_ADEC_MODE_PACK` 提交；头中的 `0x50` 表示 80 个 16 位字，即 160 个
  G.711 样本。800 字节 RTP 负载会提交 5 个 164 字节 SDK 帧。网络报文不变，
  会话结束仅丢弃不足一帧的尾部；本地报警 AAC/MP3 播放不使用此适配。

### 音视频诊断日志

媒体自有代码使用 `-O2 -g` 编译。视频状态回调使用独立锁，避免 TCP 发送回压
把本地视频线程一起阻塞；VENC 允许两帧在途，不再因一帧尚未完成就丢弃输入。
YUV 文字填充按行写 Y、按色度块写 UV。VPSS CPU 图像和 VENC 输入使用缓存
映射，取得硬件帧后、归还 VPSS 帧前和送入 VENC 前显式同步缓存，避免慢速
非缓存整帧拷贝与像素写入，也保证 AI 框和水印进入编码数据。VENC 通道禁止
额外的帧率转换与码控丢帧，RC 目标仍为 25 FPS。

`[video] VENC input fps=... ms{prepare,send,drain}` 区分输入准备、SDK 送帧与
取流耗时；`[yolov8][venc] stats: fps=... target=25` 是实际编码输出帧率，不能
用主循环 FPS 代替。缓存同步及通道属性设置失败会保留 SDK 返回码。

- `[video]` 每 5 秒打印实际处理 FPS、解码/业务/编码平均及最大耗时（ms）、
  RTSP 队列深度、丢包累计、VENC 在途数。业务耗时包含 AI 叠加、融合与 JPEG
  抓拍；较大的 business 最大值可以识别抓拍/融合引发的偶发停顿。
- `[audio-output]` 打印 `/dev/acodec` 采样时钟和 DAC 配置、AO 音量与功放 GPIO
  状态；ADEC/AO 队列每 5 秒采样一次，提交失败保留 SDK 返回码。
- `[A2H]` 打印 TCP/UDP 建链、7 字节身份发送、封装模式及首个有效 RTP。
  `rx` 是已解析包数，`submitted` 是成功交给 ADEC 的包数，`bytes` 为负载字节数；
  `drops` 区分非法头、SSRC 不符、负载类型不符和重复/迟到包。
- `[broadcast-audio]` 每 5 秒打印当前输入负载长度、对应 SDK 帧数、会话累计
  SDK 帧数、私有帧头和未组成完整帧的样本数；停止时打印丢弃的尾部样本数。
  SDK 接收成功仅代表提交成功，最终音质需要目标板实测。
- `failed stage=connect` 表示建链失败，`TCP-length`/`TCP-body/playback`
  结合 errno 与 `[audio-output]` 区分断线、残帧超时和解码提交失败。
  已发送身份但 `rx=0` 时检查媒体服务器是否识别终端号并向该连接发送 RTP。

板端验证时同时观察 `[video]` 与 `[yolov8][venc] stats`，先对比未喊话和喊话
两种状态；开发机回环测试不验证物理功放、DAC 输出或实际端到端帧率。

`A3H` 数据域固定为 `通道(1) + SSRC(4，大端)`，应答为
`通道(1) + 结果码(2，大端) + SSRC(4，大端)`：0=成功，1=SSRC 不存在，
2=通道错误，3=参数错误（含停止请求长度错误）。错误的停止请求不会中断当前广播。

本机网络回环测试使用替代音频输出，不访问板端硬件：

```bash
g++ -std=c++11 -Wall -Wextra -Werror -pthread -Isrc \
    tests/audio_broadcast_test.cpp src/audio_broadcast.cpp -o /tmp/onvif_audio_broadcast_test
/tmp/onvif_audio_broadcast_test
```

广播 G.711 封装测试覆盖 800 字节包、奇数长度、跨包拼帧、样本顺序和会话重置：

```bash
g++ -std=c++11 -Wall -Wextra -Werror -Isrc \
    tests/audio_broadcast_g711_test.cpp -o /tmp/onvif_broadcast_g711_test
/tmp/onvif_broadcast_g711_test
```

## 开发验证

默认配置的路径、生成内容和原子写入集中在 `src/default_config.cpp/.h`，业务模块
保留读取、校验、热更新及运行时设置。各模块初始化时调用统一接口，文件缺失或
为零字节时补齐默认值，非空文件由原模块继续解析，不因格式错误而自动覆盖。
UDP 原有的无效配置回退和缺失字段补齐仍按原流程保存，但写入改用统一原子接口。

| 配置 | 默认路径 | 新文件权限 |
| --- | --- | --- |
| 音频报警与广播 | `/opt/sample/svp/alarm.conf` | `0644` |
| 设备 | `./device.conf` | `0644` |
| RTSP 认证 | `./rtsp_auth.conf` | `0600` |
| UDP 上线 | `./udp_online.conf` | `0644` |
| 雷达 SDK | `/opt/sample/svp/SPC865_config.json` | `0644` |

相对路径仍以程序工作目录为准；父目录须已存在，已有普通文件修复或保存时保留
其访问权限。UDP 默认地址、端口、网卡和终端编号仍使用启动参数，不在统一模块
中另行固化。RTSP 默认凭据与雷达 JSON 参数保持原值。

独立配置回归测试不访问实际部署路径或设备硬件：

```bash
g++ -std=c++11 -Wall -Wextra -Werror -pthread -Isrc \
    tests/default_config_test.cpp src/default_config.cpp -o /tmp/onvif_default_config_test
/tmp/onvif_default_config_test
```

在开发机上至少执行：

```bash
make -j4
git diff --check
file build/dxzh_qnq
```

完整功能验证必须在 Hi3519DV500 目标板完成，建议覆盖：

1. ONVIF 首次发现、缓存加载和缓存失效后的重新发现。
2. H.264 与 H.265 摄像机输入。
3. YOLO 模型加载、检测框位置、中文类别和置信度。
4. 本地 RTSP 长时间播放及断流恢复表现。
5. `00H` 至 `8AH` 的合法帧、长度错误、设备号错误和校验错误。
6. 83H 立即拍照、84H 周期上传、85H 分包、86H 结束和 87H 补包。
7. 89H UDP/TCP RTP 上送、FU-A 大包分片及网络异常返回。
8. F0H 密码/类型/文件名/大小校验，F1H 乱序和重复包，F2H 完整、坏包、缺包、超时状态及 F3H 补传。
9. `.bin` 和 `.om` 文件落盘、原子发布、回调分派以及进程中断时 `.part` 清理。
10. `/dev/ttyUSB0` 正常、无设备、无权限和 `CSQ=99` 场景。
11. 检测框和状态水印在本地 RTSP、JPEG 照片和主站 RTP 中的一致性。
12. `SIGTERM`、`SIGINT` 的资源释放。
