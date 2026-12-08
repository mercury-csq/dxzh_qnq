/**
 * @file audio_broadcast_g711.h
 * @brief 将 RTP 裸 G.711 样本转换为 SDK 语音解码器要求的帧格式。
 */
#ifndef ONVIF_AUDIO_BROADCAST_G711_H
#define ONVIF_AUDIO_BROADCAST_G711_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

/** @brief 缓存不足一帧的样本，并输出每帧包含 160 个样本的完整 SDK 帧。 */
class BroadcastG711Framer
{
public:
    enum { kSamples = 160, kHeader = 4, kFrameBytes = kSamples + kHeader };

    /** @brief 丢弃上一会话尚未组成完整帧的样本。 */
    void reset() { pending_ = 0; }

    /** @brief 返回等待组成完整帧的样本字节数。 */
    size_t pending_bytes() const { return pending_; }

    /**
     * @brief 保持跨包样本顺序，将 G.711 数据组帧后提交。
     * @param data 不含 RTP 头和 SDK 帧头的 PCMA/PCMU 原始字节。
     * @param size 可读取的样本字节数。
     * @param submit 同步提交回调，必须在返回前消费或复制完整帧。
     * @return 输入无效或提交失败时返回 false，调用方须结束当前会话。
     * @note 不填充额外样本；重置时丢弃末尾不足一帧的样本。
     */
    template <typename Submit>
    bool push(const uint8_t *data, size_t size, Submit submit)
    {
        if ((!data && size) || pending_ == kSamples)
            return false;
        while (size)
        {
            // SDK 将帧头第 3 字节解释为负载长度，单位为 16 位字。
            // SDK 支持每帧 160 个 G.711 样本，在 8 kHz 下对应 20 ms。
            const size_t count = std::min(size, size_t(kSamples) - pending_);
            std::memcpy(frame_ + kHeader + pending_, data, count);
            pending_ += count;
            data += count;
            size -= count;
            if (pending_ == kSamples)
            {
                frame_[0] = 0;
                frame_[1] = 1;
                frame_[2] = kSamples / 2;
                frame_[3] = 0;
                if (!submit(frame_, size_t(kFrameBytes)))
                    return false;
                pending_ = 0;
            }
        }
        return true;
    }

private:
    uint8_t frame_[kFrameBytes]{};
    size_t pending_ = 0;
};

#endif
