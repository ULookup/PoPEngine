// 为 QUIC 可靠流按四字节网络序前缀组帧，分段到达和多帧合并均按序交付。
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>

#include "engine/net/transport.h"

namespace pop {

// 一条接收流独占本对象，只保留当前未完成帧的长度与已到达字节。
class StreamFrameReader {
 public:
  // 长度越界时报错。每次完整取帧后移交所有权并继续处理剩余字节。
  template <typename Deliver>
  void read(std::span<const std::uint8_t> bytes, const Deliver& deliver) {
    while (!bytes.empty()) {
      if (m_prefixBytes < STREAM_PREFIX_BYTES) {
        m_length = (m_length << 8) | bytes.front();
        ++m_prefixBytes;
        bytes = bytes.subspan(1);
        if (m_prefixBytes == STREAM_PREFIX_BYTES) {
          if (!m_length || m_length > MAX_REALTIME_FRAME_BYTES) {
            throw std::invalid_argument("invalid stream frame length");
          }
          m_body.reserve(m_length);
        }
        continue;
      }

      const auto count = std::min(bytes.size(), m_length - m_body.size());
      m_body.insert(m_body.end(), bytes.begin(), bytes.begin() + count);
      bytes = bytes.subspan(count);
      if (m_body.size() == m_length) {
        m_prefixBytes = 0;
        m_length = 0;
        deliver(std::exchange(m_body, WireBytes{}));
      }
    }
  }

  // 对端结束发送时检查是否在一帧中途截断。
  bool incomplete() const { return m_prefixBytes != 0; }

 private:
  std::size_t m_prefixBytes = 0;  // 当前帧已读的前缀字节数。
  std::size_t m_length = 0;       // 逐字节解出的正文长度。
  WireBytes m_body;               // 仅保存已校验长度范围内的正文。
};

}  // namespace pop
