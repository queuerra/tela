#include "check.h"
#include "core/os.h"
#include "core/parse.h"
#include "encrypted_output.h"
#include "engine/media.h"
#include "output_name.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace tela;
namespace fs = std::filesystem;
namespace on = tela::cli::output_name;

int main() {
  return check::run("encrypted_output", [] {
    const check::ScratchDir scratch("encrypted_output");
    const fs::path& dir = scratch.dir;
    check::require(!check::error_of([&] { cli::EncryptedOutput bad(dir / "absent"); }).empty(), "missing key");
    on::Spec spec{dir / "out.png", {}, {}, false, false, true};
    auto first = on::reserve(spec, {});
    check::require(first.path() == dir / "out.png.gpg" && !fs::exists(spec.output), "plaintext reservation");
    check::require(on::preview(spec, {}) == dir / "out_00001.png.gpg", "wrong extension on collision");

    constexpr int w = 256, h = 128, n = 4;
    std::vector<std::uint8_t> rgb(w * h * 3 * n);
    std::uint32_t state = 123;
    for (auto& b : rgb) {
      state = state * 1664525u + 1013904223u;
      b = static_cast<std::uint8_t>(state >> 24);
    }
    {
      engine::PrivateRender privacy;
      privacy.previous = {rgb.data(), w, h, 0.0};
      const auto pic = engine::read_picture(engine::PrivateRender::previous_frame);
      check::require(pic.width == w && pic.height == h && std::equal(pic.rgb.begin(), pic.rgb.end(), rgb.begin()),
                     "previous frame mismatch");
    }
    check::require(!engine::PrivateRender::active(), "render scope leaked");
    tela_outputs out{};
    out.width = w;
    out.height = h;
    out.frame_count = 1;
    out.frames = rgb.data();
    const auto png = engine::encode_media({&out, 1}, spec.output, {}, 24, "private marker");
    check::require(png.size() > 65536 && png[0] == 137 && png[1] == 'P', "invalid in-memory PNG");
    const auto ffmpeg = engine::require_media_tool("ffmpeg", "pipe test");
    for (const char* ext : {"photo.jpg", "photo.webp"}) {
      const auto bytes = engine::encode_media({&out, 1}, ext, {}, 24, {});
      check::require(!bytes.empty(), "empty image");
    }
    std::vector<float> audio(2 * 8000, 0.125f);
    out.audio = audio.data();
    out.audio_samples = 8000;
    out.audio_rate = 48000;
    out.frame_count = n;
    const tela_outputs shots[] = {out, out};
    engine::VideoEncodeOptions codec;
    codec.codec = "libx264";
    const auto movie = engine::encode_media(shots, "movie.mp4", codec, 24, "private marker");
    auto decode = [&](std::string_view stream, std::string_view format) {
      os::Process proc({ffmpeg, "-v", "error", "-i", "pipe:0", "-map", std::string(stream), "-f",
                        std::string(format), "pipe:1"}, true, true);
      return proc.communicate(movie.data(), movie.size());
    };
    const auto frames = decode("0:v", "rawvideo");
    check::require(frames.size() == w * h * 3 / 2 * n * 2, "multi-shot frame count: " + std::to_string(frames.size()));
    check::require(decode("0:a", "f32le").size() >= audio.size() * 2 * sizeof(float), "missing audio track");
    tela_outputs dub = out;
    dub.frames = nullptr;
    dub.frame_count = 0;
    const auto wav = engine::encode_media({&dub, 1}, "audio.wav", {}, 24, {});
    check::require(wav.size() > 32000 && wav[0] == 'R', "missing WAV");

    if (const char* key = std::getenv("TELA_TEST_PUBKEY")) {
      const auto gpg = engine::require_media_tool("gpg", "roundtrip");
      cli::EncryptedOutput recipient(parse::path_from_utf8(key));
      auto roundtrip = [&](const fs::path& dst, const auto& bytes) {
        recipient.write(dst, bytes);
        os::Process proc({gpg, "--batch", "--no-tty", "--decrypt", parse::utf8_from_path(dst)}, false, true);
        const auto result = proc.read_all();
        check::require(proc.finish() == 0 && result == bytes, "OpenPGP round trip");
      };
      roundtrip(first.path(), png);
      roundtrip(dir / "movie.mp4.gpg", movie);
      roundtrip(dir / "audio.wav.gpg", wav);
      check::require(!check::error_of([&] { cli::EncryptedOutput bad(first.path()); }).empty(), "accepted invalid key");
    }
    for (const auto& entry : fs::directory_iterator(dir))
      check::require(entry.path().extension() == ".gpg", "plaintext left behind");
  });
}
