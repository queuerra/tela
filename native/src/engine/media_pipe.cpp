#include "engine/media_pipe.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace tela::engine {
namespace {

struct Header {
  std::vector<std::uint8_t> bytes;

  void be32(std::uint32_t n) {
    for (int i = 24; i >= 0; i -= 8) bytes.push_back(static_cast<std::uint8_t>(n >> i));
  }
  void element(std::uint32_t id, std::size_t size) {
    if (size >= 0x0fffffff) throw std::runtime_error("media pipe: block too large");
    for (int i = 24; i >= 0; i -= 8)
      if (id >> i) bytes.push_back(static_cast<std::uint8_t>(id >> i));
    be32(0x10000000u | static_cast<std::uint32_t>(size));
  }
  void number(std::uint32_t id, std::uint32_t n) { element(id, 4); be32(n); }
  void text(std::uint32_t id, std::string_view s) {
    element(id, s.size());
    bytes.insert(bytes.end(), s.begin(), s.end());
  }
  void group(std::uint32_t id, const Header& h) {
    element(id, h.bytes.size());
    bytes.insert(bytes.end(), h.bytes.begin(), h.bytes.end());
  }
  void send(const os::Process& proc) const { proc.write_all(bytes.data(), bytes.size()); }
};

void send_header(const os::Process& proc, const tela_outputs& out, double fps) {
  Header ebml, info, video, vtrack, tracks, header;
  ebml.text(0x4282, "matroska");
  ebml.number(0x4287, 4);
  ebml.number(0x4285, 2);
  header.group(0x1a45dfa3, ebml);
  header.be32(0x18538067);  // Segment of unknown length
  header.bytes.push_back(0xff);
  info.number(0x2ad7b1, 1000000);  // 1 ms per tick
  info.text(0x4d80, "tela");
  info.text(0x5741, "tela");
  header.group(0x1549a966, info);
  video.number(0xb0, out.width);
  video.number(0xba, out.height);
  video.text(0x2eb524, "RGB\x18");
  vtrack.number(0xd7, 1);
  vtrack.number(0x73c5, 1);
  vtrack.number(0x83, 1);
  vtrack.text(0x86, "V_UNCOMPRESSED");
  vtrack.number(0x23e383, static_cast<std::uint32_t>(std::round(1e9 / fps)));
  vtrack.group(0xe0, video);
  tracks.group(0xae, vtrack);
  if (out.audio_samples > 0) {
    Header audio, atrack;
    audio.number(0xb5, std::bit_cast<std::uint32_t>(static_cast<float>(out.audio_rate)));
    audio.number(0x9f, 2);
    audio.number(0x6264, 32);
    atrack.number(0xd7, 2);
    atrack.number(0x73c5, 2);
    atrack.number(0x83, 2);
    atrack.text(0x86, "A_PCM/FLOAT/IEEE");
    atrack.group(0xe1, audio);
    tracks.group(0xae, atrack);
  }
  header.group(0x1654ae6b, tracks);
  header.send(proc);
}

void send_block(const os::Process& proc, std::uint32_t track, double seconds, const void* data, std::size_t n) {
  Header block, cluster;
  block.number(0xe7, static_cast<std::uint32_t>(std::round(seconds * 1000)));
  block.element(0xa3, 4 + n);  // SimpleBlock, zero relative timestamp, keyframe
  block.be32(0x80000080u | (track << 24));
  cluster.element(0x1f43b675, block.bytes.size() + n);
  cluster.send(proc);
  block.send(proc);
  proc.write_all(data, n);
}

}

void pipe_clips(const os::Process& proc, std::span<const tela_outputs> clips, double fps) {
  if (clips.empty() || !(fps >= 0.25 && fps <= 1000)) throw std::runtime_error("media pipe: invalid clips or fps");
  const auto& first = clips.front();
  const bool audio = first.audio_samples > 0;
  std::int64_t frames = 0, samples = 0;
  for (const auto& clip : clips) {
    if (!clip.frames || clip.frame_count < 1 || clip.width <= 0 || clip.height <= 0 ||
        clip.width != first.width || clip.height != first.height || audio != (clip.audio_samples > 0) ||
        (audio && (!clip.audio || clip.audio_rate <= 0 || clip.audio_rate != first.audio_rate)))
      throw std::runtime_error("media pipe: shots must have matching frame sizes and audio tracks");
    if (frames == 0) send_header(proc, clip, fps);
    const std::size_t stride = std::size_t(clip.width) * clip.height * 3;
    int pos = 0;
    for (int i = 0; i < clip.frame_count; ++i) {
      send_block(proc, 1, double(frames) / fps, clip.frames + i * stride, stride);
      ++frames;
      if (!audio) continue;
      const int end = i + 1 == clip.frame_count ? clip.audio_samples :
          static_cast<int>(std::min(double(clip.audio_samples), std::round(double(i + 1) * clip.audio_rate / fps)));
      if (end > pos) {
        send_block(proc, 2, double(samples) / clip.audio_rate, clip.audio + 2ull * pos, (end - pos) * 2ull * sizeof(float));
        samples += end - pos;
        pos = end;
      }
    }
  }
}

}
